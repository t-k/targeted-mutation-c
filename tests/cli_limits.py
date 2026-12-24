#!/usr/bin/env python3
"""Repeatable target options are honoured up to their limit and refused beyond it, never dropped.

Usage: cli_limits.py <tmtc> <scratch dir>
"""
import json
import os
import shutil
import subprocess
import sys

tmtc, scratch = sys.argv[1], os.path.realpath(sys.argv[2])


def run(args, cwd=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=600, cwd=cwd)


# 300 functions, one comparison each, on lines 2, 5, 8, ...
N = 300
proj = os.path.join(scratch, "many")
os.makedirs(proj)
with open(os.path.join(proj, "x.c"), "w") as f:
    for i in range(N):
        f.write(f"int f{i}(int a) {{\n  return a < {i + 1};\n}}\n")
lines = [3 * i + 2 for i in range(N)]

# Every one of 300 single-line ranges counts (the 33rd and later were dropped before)
args = [tmtc, "list", "--dir", proj, "--no-config", "--format", "json"]
for ln in lines:
    args += ["--lines", f"x.c:{ln}-{ln}"]
res = run(args + ["x.c"])
assert res.returncode == 0, res.stderr[-800:]
got = {fd["line"] for fd in json.loads(res.stdout)["findings"]}
assert got == set(lines), f"lines: {len(got)} of {N} ranges mutated"

# Beyond the limit, an error instead of a silent drop
args = [tmtc, "list", "--dir", proj, "--no-config", "--format", "json"]
for k in range(1025):
    args += ["--lines", f"x.c:{k + 1}"]
res = run(args + ["x.c"])
assert res.returncode == 1 and "too many --lines ranges (maximum 1024)" in res.stderr, res.stderr[-800:]
args = [tmtc, "list", "--dir", proj, "--no-config", "--format", "json"]
for k in range(65):
    args += ["--exclude", f"none{k}.c"]
res = run(args + ["x.c"])
assert res.returncode == 1 and "too many --exclude patterns (maximum 64)" in res.stderr, res.stderr[-800:]
with open(os.path.join(proj, "tmt.toml"), "w") as f:
    f.write("".join(f'exclude = "none{k}.c"\n' for k in range(65)))
res = run([tmtc, "list", "--dir", proj, "--format", "json", "x.c"])
assert res.returncode == 1 and "too many exclude patterns (maximum 64)" in res.stderr, res.stderr[-800:]
os.remove(os.path.join(proj, "tmt.toml"))
# The same through an instrumented build (tmt-cc): every range, and include and exclude patterns past
# 4 KB of text, reach the compiler wrapper (it read 32 ranges and a 4 KB pattern list before)
with open(os.path.join(proj, "z.c"), "w") as f:
    f.write("int z(int a) {\n  return a > 7;\n}\n")
with open(os.path.join(proj, "w.c"), "w") as f:  # compiled, but no target
    f.write("int w(int a) {\n  return a > 9;\n}\n")
with open(os.path.join(proj, "main.c"), "w") as f:
    f.write("int main(void) { return 0; }\n")
pad = "d" * 200
args = [tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--timeout-as-killed",
        "--build-cmd", "for f in x z w main; do $CC -c $f.c -o $f.o || exit 1; done; $CC x.o z.o w.o main.o -o app",
        "--test-cmd", "./app"]
picked = lines[::2]  # 150 ranges: the lines between them stay out
for ln in picked:
    args += ["--lines", f"x.c:{ln}-{ln}"]
args += ["--lines", "z.c:1-3"]
for k in range(25):
    args += ["--exclude", f"{pad}{k}/*.c"]
args += ["--exclude", "z.c"]
res = run(args + [f"{pad}{k}/a.c" for k in range(25)] + ["x.c", "z.c"])
rep = json.loads(res.stdout) if res.stdout.startswith("{") else None
assert rep is not None and rep["summary"]["incomplete"] == 0, f"rc={res.returncode} {res.stderr[-800:]} {res.stdout[:400]}"
got = {(fd["file"], fd["line"]) for fd in rep["findings"]}
x_lines = {ln for (fl, ln) in got if fl == "x.c"}
assert x_lines == set(picked), f"instrumented: {len(x_lines & set(picked))} of {len(picked)} ranges, {len(x_lines - set(picked))} outside"
assert not any(fl == "z.c" for (fl, _) in got), f"instrumented: an exclude past 4 KB was dropped: {sorted(got)[:5]}"
assert not any(fl == "w.c" for (fl, _) in got), f"instrumented: a source that is no target was mutated: {sorted(got)[:5]}"
# A range path is passed to tmt-cc as written (a leading blank was lost)
with open(os.path.join(proj, " lead.c"), "w") as f:
    f.write("int l1(int a) {\n  return a < 3;\n}\nint l2(int a) {\n  return a > 4;\n}\n")
res = run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--timeout-as-killed",
           "--build-cmd", "$CC -c ' lead.c' -o lead.o && $CC -c main.c -o main.o && $CC lead.o main.o -o app",
           "--test-cmd", "./app", "--lines", " lead.c:2", " lead.c"])
rep_lead = json.loads(res.stdout) if res.stdout.startswith("{") else None
assert rep_lead is not None and {fd["line"] for fd in rep_lead["findings"]} == {2}, \
    f"leading blank: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
os.remove(os.path.join(proj, " lead.c"))
# A build that puts something else at the target list's name keeps it (with a kept --work-dir)
kept_wd = os.path.join(scratch, "kept-wd")
res = run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--timeout-as-killed", "--work-dir", kept_wd,
           "--build-cmd", '$CC -c z.c -o z.o && $CC -c main.c -o main.o && $CC z.o main.o -o app && '
                          'mv "$TMT_TARGETS_FILE" "$TMT_TARGETS_FILE.moved" && echo user-data > "$TMT_TARGETS_FILE"',
           "--test-cmd", "./app", "z.c"])
user_files = [f for f in os.listdir(kept_wd) if f.startswith("targets-") and f.endswith(".tsv")]
assert len(user_files) == 1 and open(os.path.join(kept_wd, user_files[0])).read() == "user-data\n", \
    f"replaced target list: {os.listdir(kept_wd)} {res.stderr[-400:]}"
assert "was replaced during the build; left in place" in res.stderr, res.stderr[-400:]
# ... and the run fails: a compile after the change may have left a target uninstrumented
assert res.returncode != 0 and "changed tmt-cc's target list" in res.stdout + res.stderr, res.stdout[:400]
# A list changed in place, between two compiles and under --quiet, fails the run too
res = run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
           "--build-cmd", '$CC -c main.c -o main.o && printf "I\\tmain.c\\n" > "$TMT_TARGETS_FILE" && '
                          '$CC -c z.c -o z.o && $CC z.o main.o -o app',
           "--test-cmd", "./app", "z.c"])
assert res.returncode != 0 and "changed tmt-cc's target list" in res.stdout + res.stderr, \
    f"list changed in place: {res.stdout[:400]} {res.stderr[-400:]}"
for name in ("z.c", "w.c", "main.c"):
    os.remove(os.path.join(proj, name))
# A build that removes the list between two compiles and hides the failing one fails the run too
for name, body in (("z.c", "int zf(int a) {\n  return a < 3;\n}\n"), ("w.c", "int wf(int a) {\n  return a > 3;\n}\n"),
                   ("main.c", "int zf(int a);\nint main(void) { return zf(2) == 1 && zf(3) == 0 ? 0 : 1; }\n")):
    with open(os.path.join(proj, name), "w") as f:
        f.write(body)
res = run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
           "--build-cmd", '$CC -c z.c -o z.o && $CC -c main.c -o main.o && $CC z.o main.o -o app && '
                          'rm -f "$TMT_TARGETS_FILE"; $CC -c w.c -o w.o; test -x app',
           "--test-cmd", "./app", "z.c", "w.c"])
assert res.returncode != 0 and "changed tmt-cc's target list" in res.stdout + res.stderr, \
    f"list removed: {res.stdout[:400]} {res.stderr[-400:]}"
for name in ("z.c", "w.c", "main.c"):
    os.remove(os.path.join(proj, name))
print("[cli] S25 --lines takes up to 1024 ranges and --exclude 64 patterns; more is an error.")

# --since: every changed hunk counts, and a diff beyond the limits is an error
git = ["git", "-c", "user.email=t@example.invalid", "-c", "user.name=t"]
for cmd in (["init", "-q"], ["add", "."], ["commit", "-qm", "init"]):
    subprocess.run(git + cmd, cwd=proj, check=True, capture_output=True)
with open(os.path.join(proj, "x.c"), "w") as f:
    for i in range(N):
        f.write(f"int f{i}(int a) {{\n  return a < {i + 2};\n}}\n")
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 0, res.stderr[-800:]
got = {fd["line"] for fd in json.loads(res.stdout)["findings"]}
assert got == set(lines), f"since: {len(got)} of {N} hunks mutated"
subprocess.run(git + ["commit", "-qam", "change"], cwd=proj, check=True, capture_output=True)
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 0 and json.loads(res.stdout)["findings"] == [], f"empty diff: {res.stdout[:600]}"
# A clean tree with a target path, and a change that only deletes lines: nothing to mutate (the
# whole file was scanned before, with no range to hold it to)
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", "x.c"])
assert res.returncode == 0 and json.loads(res.stdout)["findings"] == [], f"empty diff, x.c: {res.stdout[:600]}"
with open(os.path.join(proj, "x.c")) as f:
    body = f.read()
with open(os.path.join(proj, "x.c"), "w") as f:
    f.write(body.replace("int f0(int a) {\n  return a < 2;\n}\n", ""))
for extra in ([], ["x.c"]):
    res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"] + extra)
    assert res.returncode == 0 and json.loads(res.stdout)["findings"] == [], f"deletion only {extra}: {res.stdout[:600]}"
# diff.noprefix in the user's Git configuration does not hide a change
with open(os.path.join(proj, "x.c"), "w") as f:
    f.write(body.replace("return a < 2;", "return a <= 2;"))
subprocess.run(["git", "config", "diff.noprefix", "true"], cwd=proj, check=True)
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 0 and {fd["line"] for fd in json.loads(res.stdout)["findings"]} == {2}, \
    f"noprefix: {res.stdout[:600]} {res.stderr[-400:]}"
subprocess.run(["git", "checkout", "-q", "--", "x.c"], cwd=proj, check=True)
# An added line that starts with "++" is no file header: the hunks after it in that file count
with open(os.path.join(proj, "x.c"), "w") as f:
    f.write("int counter;\nvoid bump(void) {\n++ counter;\n}\n" + body.replace("return a < 300;", "return a <= 300;"))
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 0 and 3 * 298 + 2 + 4 in {fd["line"] for fd in json.loads(res.stdout)["findings"]}, \
    f"'++' line: {res.stdout[:600]} {res.stderr[-400:]}"
subprocess.run(["git", "checkout", "-q", "--", "x.c"], cwd=proj, check=True)
# --lines with --since is an error (their ranges were added together, bringing back unchanged lines)
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", "--lines", "x.c:2", "x.c"])
assert res.returncode == 1 and "--lines cannot be combined with --since" in res.stderr, res.stderr[-400:]
# File names with a space (git ends the header with a tab) and with a quote (git quotes the name)
for odd in ("two words.c", 'q"uote.c'):
    with open(os.path.join(proj, odd), "w") as f:
        f.write("int odd(int a) {\n  return a < 5;\n}\n")
subprocess.run(git + ["add", "--", "two words.c", 'q"uote.c'], cwd=proj, check=True)
subprocess.run(git + ["commit", "-qm", "odd names"], cwd=proj, check=True, capture_output=True)
for odd in ("two words.c", 'q"uote.c'):
    with open(os.path.join(proj, odd), "w") as f:
        f.write("int odd(int a) {\n  return a <= 5;\n}\n")
    res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", odd])
    assert res.returncode == 0 and {(fd["file"], fd["line"]) for fd in json.loads(res.stdout)["findings"]} == {(odd, 2)}, \
        f"{odd}: {res.stdout[:600]} {res.stderr[-400:]}"
subprocess.run(git + ["commit", "-qam", "odd names changed"], cwd=proj, check=True, capture_output=True)
# ... also untracked (git ls-files quotes such a name unless asked not to)
with open(os.path.join(proj, 'u"ntracked.c'), "w") as f:
    f.write("int un(int a) {\n  return a < 5;\n}\n")
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", 'u"ntracked.c'])
assert res.returncode == 0 and {fd["file"] for fd in json.loads(res.stdout)["findings"]} == {'u"ntracked.c'}, \
    f"untracked quoted: {res.stdout[:600]} {res.stderr[-400:]}"
os.remove(os.path.join(proj, 'u"ntracked.c'))
# A name with a newline cannot reach tmt-cc's line-based target list: an error, not a dropped file
with open(os.path.join(proj, "new\nline.c"), "w") as f:
    f.write("int nl(int a) {\n  return a < 5;\n}\n")
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 1 and "cannot take the untracked file" in res.stderr, f"newline: {res.stdout[:300]} {res.stderr[-400:]}"
# ... unless target paths leave it out
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", "x.c"])
assert res.returncode == 0 and json.loads(res.stdout)["findings"] == [], f"newline outside the targets: {res.stderr[-400:]}"
os.remove(os.path.join(proj, "new\nline.c"))
# A changed tracked file with a path of more than 511 bytes, outside the target paths: no error
deep = os.path.join(*(["d" * 200] * 3))
os.makedirs(os.path.join(proj, deep))
with open(os.path.join(proj, deep, "deep.c"), "w") as f:
    f.write("int deep(int a) {\n  return a < 5;\n}\n")
subprocess.run(git + ["add", "--", os.path.join(deep, "deep.c")], cwd=proj, check=True)
subprocess.run(git + ["commit", "-qm", "deep"], cwd=proj, check=True, capture_output=True)
with open(os.path.join(proj, deep, "deep.c"), "w") as f:
    f.write("int deep(int a) {\n  return a <= 5;\n}\n")
with open(os.path.join(proj, "x.c")) as f:
    x_now = f.read()
with open(os.path.join(proj, "x.c"), "w") as f:
    f.write(x_now.replace("return a < 2;", "return a <= 2;", 1))
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", "x.c"])
assert res.returncode == 0 and {fd["line"] for fd in json.loads(res.stdout)["findings"]} == {2}, \
    f"deep path outside the targets: {res.stdout[:400]} {res.stderr[-400:]}"
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", "d" * 200])
assert res.returncode == 1 and "cannot take" in res.stderr, f"deep path in the targets: {res.stderr[-400:]}"
subprocess.run(git + ["commit", "-qam", "deep changed"], cwd=proj, check=True, capture_output=True)
# analyze with a target path on a clean tree, when the build has nothing to recompile: no mutant, no error
with open(os.path.join(proj, "main.c"), "w") as f:
    f.write("int main(void) { return 0; }\n")
mk = "app: x.o main.o\n\t$(CC) x.o main.o -o app\nx.o: x.c\n\t$(CC) -c x.c -o x.o\nmain.o: main.c\n\t$(CC) -c main.c -o main.o\n"
with open(os.path.join(proj, "Makefile"), "w") as f:
    f.write(mk)
subprocess.run(["make", "-s"], cwd=proj, check=True, capture_output=True, env={k: v for k, v in os.environ.items() if not k.startswith("MAKE")})
res = run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD",
           "--build-cmd", "make -s", "--test-cmd", "./app", "x.c"])
assert res.returncode == 0 and json.loads(res.stdout)["summary"]["mutants_total"] == 0, \
    f"clean analyze: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
for name in ("main.c", "Makefile", "app", "x.o", "main.o"):
    os.remove(os.path.join(proj, name))
# A pr-revert mutant that puts back a call that sends signals does not run: the current text has none.
# kill is a stub of the test program, which writes down the mutants it ran with
ran = os.path.join(scratch, "ran.log")
with open(os.path.join(proj, "sig.c"), "w") as f:
    f.write("int kill(int, int);\nint sends(int a) { if (a < 3) { (void)kill(0, 0); return 1; } return 0; }\n")
with open(os.path.join(proj, "sig_test.c"), "w") as f:
    f.write('#include <stdio.h>\n#include <stdlib.h>\nint sends(int);\nint kill(int a, int b) { (void)a; (void)b; return 0; }\n'
            'int main(void) {\n  const char *file = getenv("TMT_MUTANT_FILE");\n'
            '  if (file) { FILE *f = fopen(RAN, "a"); if (f) { fprintf(f, "%s\\n", file); fclose(f); } }\n'
            '  return !(sends(2) == 1 && sends(4) == 0);\n}\n')
subprocess.run(git + ["add", "--", "sig.c", "sig_test.c"], cwd=proj, check=True)
subprocess.run(git + ["commit", "-qm", "sends a signal"], cwd=proj, check=True, capture_output=True)
with open(os.path.join(proj, "sig.c"), "w") as f:
    f.write("int sends(int a) { return a < 3; }\n")
revert = [tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--quiet", "--since", "HEAD", "--undo-changes",
          "--rule", "pr-revert", "--build-cmd", f"$CC '-DRAN=\"{ran}\"' sig.c sig_test.c -o sig", "--test-cmd", "./sig", "sig.c"]
res = run(revert)
assert res.returncode == 1 and "sig.c calls kill()" in res.stderr and not os.path.exists(ran), \
    f"revert to a signal call: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
# ... nor when git cannot tell what the text was as it is checked, but can when the mutant would run
fake_bin = os.path.join(scratch, "fake-bin")
os.makedirs(fake_bin)
with open(os.path.join(fake_bin, "git"), "w") as f:
    f.write(f"""#!/bin/sh
for arg in "$@"; do
  case $arg in
    show) mkdir '{scratch}/show-failed' 2>/dev/null && exit 128 ;;
  esac
done
exec '{shutil.which("git")}' "$@"
""")
os.chmod(os.path.join(fake_bin, "git"), 0o755)
res = subprocess.run(revert, capture_output=True, text=True, timeout=600,
                     env=dict(os.environ, PATH=fake_bin + os.pathsep + os.environ["PATH"]))
assert os.path.isdir(os.path.join(scratch, "show-failed")), res.stderr[-600:]
assert res.returncode == 1 and "sig.c cannot be read to check it" in res.stderr and not os.path.exists(ran), \
    f"revert that cannot be checked: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
res = run(revert + ["--allow-signal-code"])
assert res.returncode == 2 and open(ran).read().split() == ["sig.c"], \
    f"revert allowed: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
subprocess.run(["git", "checkout", "-q", "--", "sig.c"], cwd=proj, check=True)
# A file the change added has no old text to put back: no signal is suspected in it, whether it is the only one
# or Git fails for another, and below a directory of the repository too
os.makedirs(os.path.join(proj, "sub"))
for name in ("new_one.c", os.path.join("sub", "new_two.c")):
    with open(os.path.join(proj, name), "w") as f:
        f.write("int fresh(int a) { return a < 3; }\n")
subprocess.run(git + ["add", "--", "new_one.c", "sub"], cwd=proj, check=True)
subprocess.run(git + ["commit", "-qm", "new files"], cwd=proj, check=True, capture_output=True)
with open(os.path.join(proj, "fresh_test.c"), "w") as f:
    f.write("int fresh(int); int main(void) { return !(fresh(2) == 1 && fresh(4) == 0); }\n")
for where, source, test in ((proj, "new_one.c", "fresh_test.c"), (os.path.join(proj, "sub"), "new_two.c", "../fresh_test.c")):
    for rule, codes in ((["--rule", "pr-revert"], (3,)), ([], (2,))):
        res = run([tmtc, "analyze", "--dir", where, "--no-config", "--format", "json", "--quiet", "--since", "HEAD^", "--undo-changes", *rule,
                   "--build-cmd", f"$CC {source} {os.path.abspath(os.path.join(where, test))} -o fresh", "--test-cmd", "./fresh", source])
        found = json.loads(res.stdout)["findings"]
        assert "signal" not in res.stderr and [m["verdict"] for m in found if m["rule"] == "pr-revert"] == ["non-viable"], \
            f"added file {source} {rule}: rc={res.returncode} {res.stdout[:900]} {res.stderr[-600:]}"
        assert rule or res.returncode in codes, f"added file {source}: rc={res.returncode} {res.stderr[-600:]}"
# ... but when Git cannot list the old revision either, nothing is known of it
with open(os.path.join(fake_bin, "git"), "w") as f:
    f.write(f"""#!/bin/sh
for arg in "$@"; do
  case $arg in show|ls-tree) exit 128 ;; esac
done
exec '{shutil.which("git")}' "$@"
""")
res = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--quiet", "--since", "HEAD^", "--undo-changes",
                      "--rule", "pr-revert", "--build-cmd", "$CC new_one.c fresh_test.c -o fresh", "--test-cmd", "./fresh", "new_one.c"],
                     capture_output=True, text=True, timeout=600, env=dict(os.environ, PATH=fake_bin + os.pathsep + os.environ["PATH"]))
assert res.returncode == 1 and "new_one.c cannot be read to check it" in res.stderr, f"git fails: rc={res.returncode} {res.stderr[-600:]}"
big = os.path.join(scratch, "big")
os.makedirs(big)
with open(os.path.join(big, "y.c"), "w") as f:
    f.write("".join(f"int g{i}(int a) {{ return a < {i}; }}\n\n" for i in range(1100)))
for cmd in (["init", "-q"], ["add", "."], ["commit", "-qm", "init"]):
    subprocess.run(git + cmd, cwd=big, check=True, capture_output=True)
with open(os.path.join(big, "y.c"), "w") as f:
    f.write("".join(f"int g{i}(int a) {{ return a <= {i}; }}\n\n" for i in range(1100)))
res = run([tmtc, "list", "--dir", big, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 1 and "has more changed ranges than the 1024 a run takes" in (res.stdout + res.stderr), \
    f"since overflow: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
# With a target path, the changes elsewhere do not count toward the limit
with open(os.path.join(big, "w.c"), "w") as f:
    f.write("int w(int a) {\n  return a < 3;\n}\n")
subprocess.run(git + ["add", "w.c"], cwd=big, check=True)
subprocess.run(git + ["commit", "-qm", "w", "--", "w.c"], cwd=big, check=True, capture_output=True)
with open(os.path.join(big, "w.c"), "w") as f:
    f.write("int w(int a) {\n  return a <= 3;\n}\n")
res = run([tmtc, "list", "--dir", big, "--no-config", "--format", "json", "--since", "HEAD", "w.c"])
assert res.returncode == 0 and {(fd["file"], fd["line"]) for fd in json.loads(res.stdout)["findings"]} == {("w.c", 2)}, \
    f"since with a target: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
# A report that cannot be written is an error, on standard output too
if os.path.exists("/dev/full"):
    with open("/dev/full", "w") as full:
        res = subprocess.run([tmtc, "list", "--dir", big, "--no-config", "--format", "json", "w.c"],
                             stdout=full, stderr=subprocess.PIPE, text=True, timeout=600)
    assert res.returncode == 1 and "cannot write the report to standard output" in res.stderr, res.stderr[-400:]
# ... and to a reader that went away
pr = subprocess.Popen([tmtc, "list", "--dir", big, "--no-config", "--format", "json", "w.c"],
                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
pr.stdout.close()
_, err_txt = pr.communicate(timeout=600)
assert pr.returncode == 1 and "cannot write the report to standard output" in err_txt, f"closed pipe: rc={pr.returncode} {err_txt[-400:]}"
res = run([tmtc, "list", "--dir", big, "--no-config", "--format", "json", "--out", os.path.join(big, "missing", "r.json"), "w.c"])
assert res.returncode == 1 and "cannot write the report to" in res.stderr, res.stderr[-400:]
print("[cli] S25 --since takes every changed hunk up to the limit, and refuses a larger diff.")

# Ctrl-C while another process holds the checkpoint lock (a reset waiting for it): an interrupted
# run (130), and the other process's checkpoint is untouched
import fcntl
import signal
import time
held = os.path.join(scratch, "held")
os.makedirs(held)
with open(os.path.join(held, "lib.c"), "w") as f:
    f.write("int lib_ge(int x) {\n  return x >= 5;\n}\n")
with open(os.path.join(held, "main.c"), "w") as f:
    f.write("int lib_ge(int x);\nint main(void) { return lib_ge(4) == 0 && lib_ge(5) == 1 ? 0 : 1; }\n")
ckpt = os.path.join(scratch, "held.ckpt")
with open(ckpt, "w") as f:
    f.write("FP2\tanother-campaign\n")
holder = open(ckpt, "r+")
fcntl.lockf(holder, fcntl.LOCK_EX)
pr = subprocess.Popen([tmtc, "analyze", "--dir", held, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
                       "--checkpoint", ckpt, "--checkpoint-reset-on-mismatch", "--build-cmd",
                       "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"],
                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
waited = 0.0
while waited < 300 and pr.poll() is None:
    time.sleep(0.5)
    waited += 0.5
    # the reset is waiting once the build is done; let it start waiting first
    if waited >= 8:
        break
assert pr.poll() is None, f"finished while the lock was held: {pr.communicate()}"
pr.send_signal(signal.SIGINT)
out_txt, err_txt = pr.communicate(timeout=60)
holder.close()
assert pr.returncode == 130 and json.loads(out_txt)["evaluation"] == "interrupted", \
    f"interrupted reset: rc={pr.returncode} {out_txt[:300]} {err_txt[-300:]}"
assert open(ckpt).read() == "FP2\tanother-campaign\n"
print("[cli] S25 Ctrl-C during a checkpoint reset waiting for another run's lock ends the run as interrupted.")
