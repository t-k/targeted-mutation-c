#!/usr/bin/env python3
"""PICT matrix for sanitizer_build_cmd (verification/pict/sanitizer_replay.tsv).

Survivors are rebuilt with sanitizer_build_cmd and tested with sanitizer_test_cmd (default:
test_cmd). Only a failure repeated in isolation kills them with evidence "sanitizer". Before that, the
unmutated project must pass in the sanitizer build, or the run fails (exit 1).

get() bounds an index with `i < n`. The tests call get(a, 4, 4) and ignore the result, so the
boundary mutant `i <= n` reads a[4] past a malloc'ed array: it survives the plain build and only
ASan catches it. The comparison-margin mutant `i < n + 1` reads there too: it is rebuilt in a form
that keeps the original result where n + 1 would overflow (as its probe does), and ASan catches it
the same way. over() has `x > 10` with no test at 10: its survivors do
nothing out of bounds and survive the sanitizer build too. big() has `len > 8` with no test at 8
or 9: its survivors (boundary and threshold) are harmless too, but flagged as out-of-bounds
suspects for the name. Survivors on `i < n` are flagged; those on `x > 10` are not. (--source-only has no comparison-margin
mutants, so only `i <= n` reads past the array there.)

Columns:
  Config    none, build (sanitizer_build_cmd only: the test command is test_cmd), build_and_test,
            test_only (sanitizer_test_cmd alone: an error)
  Unmutated passes (the unmutated project is clean in the sanitizer build) or fails (it is not:
            the sanitizer build does not compile, or its tests fail)
  Profile   targeted (probed survivors) or source_only (source-rebuilt survivors)
  Jobs      1 or 4
  Where     cli or toml

Usage: cli_sanitizer_replay.py <tmtc> <scratch dir> <pict tsv>
"""
import csv
import json
import os
import re
import shlex
import subprocess
import sys

# A test that a sanitizer aborts can take longer than the default limit on a loaded machine
ROOM = ["--timeout", "120"]
tmtc, scratch, pict_tsv = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]

SRC = r'''int get(const int *a, int n, int i) {
  if (i < n) return a[i];
  return -1;
}
int over(int x) {
  return x > 10;
}
int big(int len) {
  return len > 8;
}
'''

TEST = r'''#include <stdlib.h>
#include <string.h>
int get(const int *a, int n, int i);
int over(int x);
int big(int len);
int main(int argc, char **argv) {
  int *a = malloc(4 * sizeof(int));
  if (!a) return 2;
  for (int k = 0; k < 4; k++) a[k] = k + 1;
  int bad = 0;
  if (get(a, 4, 0) != 1 || get(a, 4, 3) != 4 || get(a, 4, 9) != -1) bad = 1;
  volatile int ignored = get(a, 4, 4); /* checked by nothing */
  (void)ignored;
  if (over(0) != 0 || over(20) != 1) bad = 1;
  if (big(0) != 0 || big(20) != 1) bad = 1;
  /* "bad" makes the unmutated program read out of bounds itself */
  if (argc > 1 && strcmp(argv[1], "bad") == 0) ignored = a[argc + 3];
  free(a);
  return bad;
}
'''

PLAIN_BUILD = "$CC -std=c11 f.c t.c -o app"
SAN_FLAGS = "-std=c11 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"

# A compiler that cannot link ASan here skips the matrix rather than failing it
probe_dir = os.path.join(scratch, "probe")
os.makedirs(probe_dir)
with open(os.path.join(probe_dir, "p.c"), "w") as f:
    f.write("int main(void) { return 0; }\n")
cc = "/usr/bin/clang" if sys.platform == "darwin" else os.environ.get("TMT_REAL_CC", "cc")
if subprocess.run(f"{cc} {SAN_FLAGS} p.c -o p && ./p", shell=True, cwd=probe_dir,
                  capture_output=True).returncode != 0:
    print("[cli] S22 sanitizer replay: SKIPPED (the compiler cannot build with ASan here)")
    sys.exit(0)

with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert rows, "empty PICT table"


def run(proj, extra, toml_lines, quiet=True):
    with open(os.path.join(proj, "tmt.toml"), "w") as f:
        f.write("\n".join(toml_lines) + "\n")
    args = [tmtc, "analyze", *ROOM, "--dir", proj, "--format", "json",
            "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app"] + extra + ["f.c"]
    if quiet:
        args.append("--quiet")
    return subprocess.run(args, capture_output=True, text=True, timeout=600)


for idx, row in enumerate(rows):
    config, unmutated, profile, jobs, where = (row["Config"], row["Unmutated"], row["Profile"], row["Jobs"],
                                               row["Where"])
    proj = os.path.join(scratch, f"row{idx}")
    os.makedirs(proj)
    with open(os.path.join(proj, "f.c"), "w") as f:
        f.write(SRC + ("#ifdef TMT_BROKEN\n#error broken sanitizer build\n#endif\n"))
    with open(os.path.join(proj, "t.c"), "w") as f:
        f.write(TEST)

    san_build = f"$CC {SAN_FLAGS} f.c t.c -o app_san"
    san_test = "./app_san"
    if unmutated == "fails":
        if config == "build":
            san_build += " -DTMT_BROKEN"  # the test command is ./app: break the build instead
        else:
            san_test = "./app_san bad"
    if config == "build":
        # build only: the tests run with test_cmd, so the sanitizer build has to produce ./app
        san_build = san_build.replace("-o app_san", "-o app")
    settings = {}
    if config in ("build", "build_and_test"):
        settings["sanitizer_build_cmd"] = san_build
    if config in ("build_and_test", "test_only"):
        settings["sanitizer_test_cmd"] = san_test

    extra = ["-j", jobs]
    if profile == "source_only":
        extra.append("--source-only")
    toml_lines = []
    for key, val in settings.items():
        if where == "cli":
            extra += ["--" + key.replace("_", "-"), val]
        else:
            toml_lines.append(f"{key} = {json.dumps(val)}")
    quiet = jobs == "4"
    res = run(proj, extra, toml_lines, quiet)
    ctx = f"row {idx} {row}: rc={res.returncode} stderr={res.stderr[-1500:]} stdout={res.stdout[:2500]}"

    if config == "test_only":
        assert res.returncode == 1, ctx
        assert "sanitizer_test_cmd requires sanitizer_build_cmd" in res.stdout + res.stderr, ctx
        continue
    if config != "none" and unmutated == "fails":
        assert res.returncode == 1, ctx
        assert "sanitizer_build_cmd" in res.stdout + res.stderr, ctx
        want = "build failed" if config == "build" else "tests failed"
        assert want in res.stdout + res.stderr, (want, ctx)
        continue

    assert res.returncode == 2, ctx  # over() keeps reported survivors
    rep = json.loads(res.stdout)
    found = rep["findings"]
    summary = rep["summary"]
    sanitized = config != "none"
    if sanitized and not quiet:
        match = re.search(
            r"^\[tmtc\] sanitizer replays: ([0-9.]+)s, (\d+) killed / (\d+) re-run "
            r"\((\d+) out-of-bounds suspect / (\d+) survivors, scope=(oob-suspect|all)\)$",
            res.stderr, re.MULTILINE)
        assert match, ctx
        assert abs(float(match[1]) - summary["phases"]["sanitizer_sec"]) <= 0.051, ctx
        assert int(match[2]) == summary["sanitizer_kills"], ctx
        assert int(match[3]) == summary["sanitizer_replays"], ctx
        assert int(match[4]) == summary["sanitizer_oob_suspects"], ctx
        assert int(match[5]) == summary["sanitizer_candidates"], ctx
        assert match[6] == summary["sanitizer_scope"] == "oob-suspect", ctx
    else:
        assert "[tmtc] sanitizer replays:" not in res.stderr, ctx
    survivors = {"input-gap", "assertion-gap", "probed-survivor", "source-survivor"}

    get_line, over_line, big_line = 2, 6, 9
    bound_survivors = 0
    margin_survivors = 0
    for fd in found:
        key = f"{fd['rule']}@{fd['line']}:{fd['col']} ({fd['replacement']}) {fd['verdict']}/{fd['evidence']}"
        repl = "".join(fd["replacement"].split())
        if fd["line"] == get_line and repl == "i<((int)(n)+1)":
            margin_survivors += 1
            if sanitized:
                assert fd["verdict"] == "killed" and fd["evidence"] == "sanitizer", f"{ctx} {key}"
            else:
                assert fd["verdict"] in survivors and fd.get("out_of_bounds_suspect") is True, f"{ctx} {key}"
                assert "sanitizer" not in fd and fd["evidence"] != "sanitizer", f"{ctx} {key}"
            continue
        reads_past = fd["line"] == get_line and repl == "i<=n"
        if reads_past:
            bound_survivors += 1
            if sanitized:
                assert fd["verdict"] == "killed" and fd["evidence"] == "sanitizer", f"{ctx} {key}"
                assert "sanitizer build" in fd.get("detail", ""), f"{ctx} {key}"
                assert not fd.get("out_of_bounds_suspect"), f"{ctx} {key}"
            else:
                assert fd["verdict"] in survivors, f"{ctx} {key}"
                assert fd.get("out_of_bounds_suspect") is True, f"{ctx} {key}"
        else:
            assert fd["evidence"] != "sanitizer", f"{ctx} {key}"
            if fd["line"] == over_line:
                assert not fd.get("out_of_bounds_suspect"), f"{ctx} {key}"
            if fd["verdict"] in survivors:
                assert fd["line"] in (over_line, big_line), f"{ctx} unexpected survivor {key}"
                if fd["line"] == big_line:
                    assert fd.get("out_of_bounds_suspect") is True, f"{ctx} {key}"
                    assert fd.get("sanitizer") == ("survived" if sanitized else None), f"{ctx} {key}"
                else:
                    if sanitized:
                        assert fd.get("sanitizer") == "skipped", f"{ctx} {key}"
                        assert "out-of-bounds suspect" in fd.get("sanitizer_skip_reason", ""), f"{ctx} {key}"
                    else:
                        assert fd.get("sanitizer") is None, f"{ctx} {key}"
    assert bound_survivors == 1, f"{ctx} the mutant that reads past the array"
    big_survivors = sum(1 for fd in found if fd["line"] == big_line and fd["verdict"] in survivors)
    over_survivors = sum(1 for fd in found if fd["line"] == over_line and fd["verdict"] in survivors)
    assert sum(1 for fd in found if fd["line"] == big_line and fd["rule"] == "integer-threshold"
               and fd["verdict"] in survivors) >= 1, f"{ctx} a threshold survivor on len"
    assert margin_survivors == (1 if profile == "targeted" else 0), f"{ctx} the margin mutant i < n + 1"
    if sanitized:
        assert summary["sanitizer_kills"] == bound_survivors + margin_survivors, ctx
        assert summary["sanitizer_replays"] == bound_survivors + margin_survivors + big_survivors, ctx
        assert summary["sanitizer_oob_suspects"] == bound_survivors + margin_survivors + big_survivors, ctx
        assert summary["sanitizer_candidates"] == bound_survivors + margin_survivors + big_survivors + over_survivors, ctx
        assert summary["sanitizer_skipped"] == over_survivors, ctx
        assert summary["sanitizer_inconclusive"] == 0, ctx
    else:
        assert summary["sanitizer_replays"] == 0 and summary["sanitizer_kills"] == 0, ctx
# Exactly one survivor: --source-only on get() alone leaves only i <= n, which the sanitizer kills
one = os.path.join(scratch, "one")
os.makedirs(one)
with open(os.path.join(one, "f.c"), "w") as f:
    f.write(SRC.split("int over")[0] + "int over(int x) { return x != 0; }\nint big(int len) { return len != 0; }\n")
with open(os.path.join(one, "t.c"), "w") as f:
    f.write(TEST.replace("over(20) != 1", "over(20) != 1 || over(-1) != 1").replace("big(20) != 1", "big(20) != 1 || big(-1) != 1"))
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", one, "--no-config", "--format", "json", "--quiet", "--source-only",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
                      "f.c"], capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
assert res.returncode == 0 and rep["summary"]["sanitizer_replays"] == 1 and rep["summary"]["sanitizer_kills"] == 1, \
    f"single survivor: rc={res.returncode} {res.stdout[:1500]} {res.stderr[-800:]}"

# Checkpoints keep sanitizer kills; --report-only reads them back and runs nothing. A checkpoint
# made with another sanitizer setting (or none) is not reused. The marker is written by every
# sanitizer test run, wherever its copy is.
ck = os.path.join(scratch, "ck")
os.makedirs(ck)
for name, text in (("f.c", SRC), ("t.c", TEST)):
    with open(os.path.join(ck, name), "w") as f:
        f.write(text)
marker = os.path.join(scratch, "ck-marker")
san = ["--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san",
       "--sanitizer-test-cmd", f"./app_san && touch {shlex.quote(marker)}"]
base = [tmtc, "analyze", *ROOM, "--dir", ck, "--no-config", "--format", "json", "--quiet", "--build-cmd", PLAIN_BUILD,
        "--test-cmd", "./app", "--checkpoint", os.path.join(ck, "ck.jsonl")]


def sanitizer_kills(stdout):
    return sorted(fd["id"] for fd in json.loads(stdout)["findings"] if fd["evidence"] == "sanitizer")


res = subprocess.run(base + san + ["f.c"], capture_output=True, text=True, timeout=600)
assert res.returncode == 2 and len(sanitizer_kills(res.stdout)) == 2, f"checkpoint run: {res.stdout[:1500]} {res.stderr[-800:]}"
first = sanitizer_kills(res.stdout)
assert os.path.exists(marker)
os.unlink(marker)
res = subprocess.run(base + san + ["--report-only", "f.c"], capture_output=True, text=True, timeout=600)
assert sanitizer_kills(res.stdout) == first and json.loads(res.stdout)["summary"]["sanitizer_replays"] == 0, \
    f"report-only: rc={res.returncode} {res.stdout[:1500]} {res.stderr[-800:]}"
assert not os.path.exists(marker), "report-only ran the sanitizer tests"
# Resuming the finished run checks the sanitizer setting again and keeps its kills, --audit included
res = subprocess.run(base + san + ["f.c"], capture_output=True, text=True, timeout=600)
assert res.returncode == 2 and sanitizer_kills(res.stdout) == first, f"resume: {res.stdout[:1500]} {res.stderr[-800:]}"
assert os.path.exists(marker), "the resumed run did not check the sanitizer build"
res = subprocess.run(base + san + ["--audit", "20", "f.c"], capture_output=True, text=True, timeout=600)
assert sanitizer_kills(res.stdout) == first and "audit-disagreement" not in res.stdout, \
    f"resume with --audit: rc={res.returncode} {res.stdout[:2000]} {res.stderr[-800:]}"
# Another sanitizer test command: the checkpoint does not match (no kill from `false`)
res = subprocess.run(base + san[:2] + ["--sanitizer-test-cmd", "false", "f.c"], capture_output=True, text=True,
                     timeout=600)
assert res.returncode == 1 and "checkpoint" in (res.stdout + res.stderr).lower(), \
    f"mismatch: rc={res.returncode} {res.stdout[:1500]} {res.stderr[-800:]}"
# A fresh run whose sanitizer tests fail on their own stops before any kill
res = subprocess.run(base[:-2] + san[:2] + ["--sanitizer-test-cmd", "false", "f.c"], capture_output=True,
                     text=True, timeout=600)
assert res.returncode == 1 and "sanitizer_build_cmd" in res.stdout and not sanitizer_kills(res.stdout), \
    f"failing sanitizer tests: rc={res.returncode} {res.stdout[:1500]}"

# With every candidate ignored nothing can be re-run: the sanitizer build is not even checked
ign = os.path.join(scratch, "ignored")
os.makedirs(ign)
with open(os.path.join(ign, "f.c"), "w") as f:
    f.write("// tmt:ignore[*] all checked elsewhere\n".join([""] + [ln + "\n" for ln in SRC.splitlines()]))
with open(os.path.join(ign, "t.c"), "w") as f:
    f.write(TEST)
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", ign, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", "false", "f.c"], capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
assert res.returncode == 0 and rep["summary"]["ignored"] > 0 and rep["summary"]["ignored"] == rep["summary"]["mutants_total"], \
    f"all ignored: rc={res.returncode} {res.stdout[:1500]} {res.stderr[-800:]}"

# Nor when every candidate is in a source left out of the copy, or is a pr-revert mutant (which
# ends as untested-change, never as a survivor)
excl = os.path.join(scratch, "excluded-source")
os.makedirs(excl)
with open(os.path.join(excl, "f.c"), "w") as f:
    f.write(SRC)
with open(os.path.join(excl, "t.c"), "w") as f:
    f.write(TEST)
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", excl, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app", "--clone-exclude", "f.c",
                      "--sanitizer-build-cmd", "false", "--sanitizer-scope", "all", "f.c"],
                     capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
assert res.returncode == 2 and rep["evaluation"] == "complete" and rep["summary"]["sanitizer_replays"] == 0, \
    f"excluded source: rc={res.returncode} {res.stdout[:1500]} {res.stderr[-800:]}"
# each survivor says why it was not re-run
alive = [fd for fd in rep["findings"] if fd["verdict"] in ("input-gap", "assertion-gap", "probed-survivor")]
assert alive and all(fd.get("sanitizer") == "skipped" and "left out of the copy" in fd["sanitizer_skip_reason"]
                     for fd in alive), alive
prr = os.path.join(scratch, "pr-revert-only")
os.makedirs(prr)
with open(os.path.join(prr, "f.c"), "w") as f:
    f.write("/* one */\nint f(int x) {\n  return x >= 5;\n}\n")
with open(os.path.join(prr, "t.c"), "w") as f:
    f.write("int f(int);\nint main(void) { return f(5) == 1 && f(4) == 0 ? 0 : 1; }\n")
git = ["git", "-c", "user.email=t@example.invalid", "-c", "user.name=t"]
for cmd in (["init", "-q"], ["add", "."], ["commit", "-qm", "init"]):
    subprocess.run(git + cmd, cwd=prr, check=True, capture_output=True)
with open(os.path.join(prr, "f.c"), "w") as f:
    f.write("/* two */\nint f(int x) {\n  return x >= 5;\n}\n")
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", prr, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app",
                      "--since", "HEAD", "--undo-changes", "--sanitizer-build-cmd", "false", "f.c"],
                     capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
assert res.returncode == 2 and [fd["verdict"] for fd in rep["findings"]] == ["untested-change"], \
    f"pr-revert only: rc={res.returncode} {res.stdout[:1500]} {res.stderr[-800:]}"

# The text and markdown reports name the suspects and suggest the sanitizer run
proj = os.path.join(scratch, "row0")
for fmt, want in (("text", "out-of-bounds suspect: a bound on an index or length; set sanitizer_build_cmd"),
                  ("markdown", "(out-of-bounds suspect)")):
    res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", proj, "--no-config", "--format", fmt, "--quiet",
                          "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app", "f.c"],
                         capture_output=True, text=True, timeout=600)
    assert res.returncode == 2 and want in res.stdout, f"{fmt}: {res.stdout[-2000:]} {res.stderr[-800:]}"
    # get(): i <= n and i < n + 1; big(): its boundary and threshold survivors
    assert res.stdout.count("out-of-bounds suspect") >= 4, f"{fmt}: {res.stdout[-2000:]}"
# With --sanitizer-scope all every survivor is re-run there, the margin one included
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", proj, "--no-config", "--format", "text", "--quiet",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
                      "--sanitizer-scope", "all",
                      "f.c"], capture_output=True, text=True, timeout=600)
assert "not re-run in the sanitizer build" not in res.stdout and "did not catch it either" in res.stdout, res.stdout[-2500:]
print(f"[cli] S22 sanitizer replay PICT matrix: {len(rows)}/{len(rows)} rows verified.")

# A margin mutant whose expression holds a comment has no one-line form: it is not re-run, and the
# report says why
cm = os.path.join(scratch, "comment")
os.makedirs(cm)
with open(os.path.join(cm, "f.c"), "w") as f:
    f.write(SRC.replace("if (i < n)", "if (i < // the length\n      n)"))
with open(os.path.join(cm, "t.c"), "w") as f:
    f.write(TEST)
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", cm, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
                      "f.c"], capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
margin = [fd for fd in rep["findings"] if fd["rule"] == "comparison-margin" and fd["line"] == 2
          and fd["replacement"].replace(" ", "").endswith("+1)")]
assert len(margin) == 1 and margin[0]["verdict"] != "killed", f"comment: {res.stdout[:1500]} {res.stderr[-600:]}"
assert margin[0].get("sanitizer") == "skipped" and "comment" in margin[0].get("sanitizer_skip_reason", ""), margin
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", cm, "--no-config", "--format", "text",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
                      "f.c"], capture_output=True, text=True, timeout=600)
assert "note: not re-run in the sanitizer build: a comparison-margin mutant" in res.stdout, res.stdout[-1500:]
# Over several lines, with no comment: rebuilt on one line, what it reads of __LINE__ would change,
# so it is not re-run either
ml = os.path.join(scratch, "multiline")
os.makedirs(ml)
with open(os.path.join(ml, "f.c"), "w") as f:
    f.write(SRC.replace("if (i < n)", "if (i <\n      n)"))
with open(os.path.join(ml, "t.c"), "w") as f:
    f.write(TEST)
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", ml, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
                      "f.c"], capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
margin = [fd for fd in rep["findings"] if fd["rule"] == "comparison-margin" and fd["line"] == 2
          and fd["replacement"].replace(" ", "").endswith("+1)")]
assert len(margin) == 1 and margin[0]["verdict"] != "killed", f"multiline: {res.stdout[:1500]} {res.stderr[-600:]}"
assert margin[0].get("sanitizer") == "skipped" and "several lines" in margin[0].get("sanitizer_skip_reason", ""), margin
print("[cli] S22 margin mutants are re-run in the sanitizer build; one that cannot be says why.")

# At the type's limit the rebuilt margin mutant does what its probe does (keeps the original
# result) instead of overflowing: UBSan finds nothing, and the survivor stays one
lim = os.path.join(scratch, "limit")
os.makedirs(lim)
with open(os.path.join(lim, "f.c"), "w") as f:
    f.write("int lt(int i, int n) {\n  return i < n;\n}\n")
with open(os.path.join(lim, "t.c"), "w") as f:
    # (the probe makes a mutant that reaches the limit non-viable, so only the sanitizer tests reach it)
    f.write("#include <limits.h>\nint lt(int i, int n);\n"
            "int main(int argc, char **argv) {\n  (void)argv;\n"
            "  if (argc > 1 && lt(0, INT_MAX) != 1) return 1;\n"
            "  return lt(0, 5) == 1 && lt(3, 2) == 0 ? 0 : 1;\n}\n")
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", lim, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san limit",
                      "f.c"], capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
plus = [fd for fd in rep["findings"] if fd["rule"] == "comparison-margin" and fd["replacement"].replace(" ", "").endswith("+1)")]
assert len(plus) == 1 and plus[0]["verdict"] != "killed" and plus[0].get("sanitizer") == "survived", \
    f"limit: {plus} {res.stderr[-800:]}"
print("[cli] S22 a rebuilt margin mutant keeps the original result at the type's limit, as its probe does.")

# An unsigned 64-bit bound (size_t), as a key scanner has it: at < len + 1 reads key[len] as
# at <= len does, and the sanitizer build catches both
u64 = os.path.join(scratch, "u64")
os.makedirs(u64)
with open(os.path.join(u64, "f.c"), "w") as f:
    f.write("#include <stddef.h>\nint has_dot(const char *key, size_t len) {\n"
            "  for (size_t at = 0; at < len; at++) {\n    if (key[at] == '.') return 1;\n  }\n  return 0;\n}\n")
with open(os.path.join(u64, "t.c"), "w") as f:
    f.write("#include <stdlib.h>\n#include <string.h>\n#include <stddef.h>\nint has_dot(const char *key, size_t len);\n"
            "int main(void) {\n  char *k = malloc(3);\n  if (!k) return 2;\n  memcpy(k, \"abc\", 3);\n"
            "  int r = has_dot(k, 3);\n  free(k);\n  return r == 0 ? 0 : 1;\n}\n")
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", u64, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", f"$CC {SAN_FLAGS} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
                      "f.c"], capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
widen = {fd["replacement"].replace(" ", ""): fd for fd in rep["findings"] if fd["line"] == 3}
assert widen["at<=len"]["verdict"] == "killed" and widen["at<=len"].get("evidence") == "sanitizer", f"u64: {widen}"
plus1 = widen["at<((unsignedlonglong)(len)+1ULL)"]
assert plus1["verdict"] == "killed" and plus1.get("evidence") == "sanitizer", f"u64: {plus1} {res.stderr[-800:]}"
print("[cli] S22 an unsigned 64-bit at < len + 1 is caught in the sanitizer build as at <= len is.")

# Only margin mutants (--rule) on a comparison over several lines: none can be re-run, so the
# sanitizer build is not even tried (a build command that fails would otherwise stop the run)
ml = os.path.join(scratch, "preflight-multiline")
os.makedirs(ml)
with open(os.path.join(ml, "f.c"), "w") as f:
    f.write("int lt(int x, int n) {\n  return x <\n         n;\n}\n")
with open(os.path.join(ml, "t.c"), "w") as f:
    f.write("int lt(int x, int n);\nint main(void) { return lt(5, 5) == 0 && lt(3, 5) == 1 ? 0 : 1; }\n")
res = subprocess.run([tmtc, "analyze", *ROOM, "--dir", ml, "--no-config", "--format", "json", "--quiet",
                      "--rule", "comparison-margin", "--build-cmd", PLAIN_BUILD, "--test-cmd", "./app",
                      "--sanitizer-build-cmd", "false", "--sanitizer-test-cmd", "./app", "f.c"],
                     capture_output=True, text=True, timeout=600)
rep = json.loads(res.stdout)
alive = [fd for fd in rep["findings"] if fd["verdict"] != "killed"]
assert res.returncode == 2 and rep["evaluation"] == "complete", f"preflight: rc={res.returncode} {res.stdout[:1200]} {res.stderr[-600:]}"
assert rep["summary"]["sanitizer_replays"] == 0, rep["summary"]
assert alive and all(fd["rule"] == "comparison-margin" and fd.get("sanitizer") == "skipped"
                     and "several lines" in fd.get("sanitizer_skip_reason", "") for fd in alive), alive
print("[cli] S22 no sanitizer build is tried when every survivor is one it would skip.")
