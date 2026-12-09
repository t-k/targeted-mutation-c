#!/usr/bin/env python3
"""S26: report format choice, baseline interrupts, multi-line source mutants, parse arguments,
instrumented outputs left in the project, the logic profile and limit guards.

Usage: cli_remaining.py <tmtc> <scratch dir> <verification/pict dir>

S26_ONLY=D1,D5 (a comma-separated list of section tags) runs only those sections.
"""
import csv
import json
import os
import pty
import signal
import subprocess
import sys
import time

tmtc, scratch, pict_dir = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]
os.makedirs(scratch, exist_ok=True)


def run(args, cwd=None, env=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=600, cwd=cwd, env=env)


def rows(name):
    with open(os.path.join(pict_dir, name)) as f:
        return list(csv.DictReader(f, delimiter="\t"))


def project(name, files):
    root = os.path.join(scratch, name)
    os.makedirs(root)
    for rel, body in files.items():
        os.makedirs(os.path.dirname(os.path.join(root, rel)) or root, exist_ok=True)
        with open(os.path.join(root, rel), "w") as f:
            f.write(body)
    return root


lib_files = {"lib.c": "int lib_ge(int x) {\n  return x >= 5;\n}\n",
             "main.c": "int lib_ge(int x);\nint main(void) { return lib_ge(4) == 0 && lib_ge(5) == 1 ? 0 : 1; }\n"}

# --- D1: the report format on stdout ------------------------------------------------------------
def section_d1():
    fmt_proj = project("fmt", {"x.c": "int f(int a) {\n  return a < 3;\n}\n"})


    def stdout_of(args, tty):
        if not tty:
            return run(args).stdout
        master, slave = pty.openpty()
        pr = subprocess.Popen(args, stdout=slave, stderr=subprocess.DEVNULL)
        os.close(slave)
        chunks = []
        while True:
            try:
                data = os.read(master, 65536)
            except OSError:
                break
            if not data:
                break
            chunks.append(data)
        pr.wait(timeout=60)
        os.close(master)
        return b"".join(chunks).decode(errors="replace")


    def kind_of(text):
        if text.startswith("{"):
            return "json"
        if text.startswith("## targeted-mutation-c Report"):
            return "markdown"
        return "text"


    for r in rows("format_select.tsv"):
        args = [tmtc, "list", "--dir", fmt_proj, "--no-config"]
        if r["Format"] != "none":
            args += ["--format", r["Format"]]
        if r["Summary"] == "yes":
            args.append("--markdown-summary")
        args.append("x.c")
        want = r["Format"] if r["Format"] != "none" else ("markdown" if r["Summary"] == "yes"
                                                          else ("text" if r["Stdout"] == "tty" else "json"))
        got = kind_of(stdout_of(args, r["Stdout"] == "tty"))
        assert got == want, f"format {r}: got {got}"
    print("[cli] S26 --markdown-summary gives Markdown on a pipe; --format always wins.")


# --- D2: a signal during the baseline is an interrupted run, not a failed baseline ---------------
def section_d2():

    cases = [("test", signal.SIGTERM, 143), ("build", signal.SIGINT, 130)]
    for stage, sig, code in cases:
        root = project(f"sig-{stage}", lib_files)
        marker = os.path.join(scratch, f"sig-{stage}.started")
        hold = f'touch "{marker}"; sleep 60'
        build = "$CC -std=c11 main.c lib.c -o app" + (f"; {hold}" if stage == "build" else "")
        test = (f"{hold}; " if stage == "test" else "") + "./app"
        outs = {k: os.path.join(scratch, f"sig-{stage}.{k}") for k in ("json", "jsonl", "sarif")}
        pr = subprocess.Popen([tmtc, "analyze", "--dir", root, "--no-config", "--quiet", "--format", "json",
                               "--json-out", outs["json"], "--jsonl-out", outs["jsonl"], "--sarif-out", outs["sarif"],
                               "--build-cmd", build, "--test-cmd", test, "lib.c"],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        deadline = time.time() + 120
        while not os.path.exists(marker) and time.time() < deadline and pr.poll() is None:
            time.sleep(0.1)
        assert os.path.exists(marker), f"{stage}: never started: {pr.communicate()}"
        pr.send_signal(sig)
        out_txt, err_txt = pr.communicate(timeout=120)
        assert pr.returncode == code, f"{stage}: rc={pr.returncode} {out_txt[:300]} {err_txt[-300:]}"
        assert json.loads(out_txt)["evaluation"] == "interrupted", out_txt[:300]
        assert json.load(open(outs["json"]))["evaluation"] == "interrupted"
        summary = [s for s in (json.loads(l) for l in open(outs["jsonl"]) if l.strip()) if s.get("type") == "summary"][0]
        assert summary["type"] == "summary" and summary["evaluation"] == "interrupted", summary
        inv = json.load(open(outs["sarif"]))["runs"][0]["invocations"][0]
        assert inv["executionSuccessful"] is False and inv.get("exitSignalNumber") == int(sig), inv
        assert "the run stopped before judging mutants" not in err_txt, err_txt[-300:]
    print("[cli] S26 a signal during the baseline build or test ends the run as interrupted (128+N) in every report.")


# --- D3: a source rebuild of an expression with a line comment and a line break in it ------------
def section_d3():
    root = project("multiline", {
        "lib.c": "int lib_lt(int x) {\n  return x < // why\n         10;\n}\n",
        "main.c": "int lib_lt(int x);\nint main(void) { return lib_lt(9) == 1 && lib_lt(10) == 0 ? 0 : 1; }\n"})
    # Linked into two programs that the test runs both: mutants are judged by rebuilding the source
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app1 && $CC -std=c11 main.c lib.c -o app2",
               "--test-cmd", "./app1 && ./app2", "lib.c"])
    rep = json.loads(res.stdout)
    verdicts = {(f["rule"], f["replacement"]): (f["verdict"], f.get("evidence")) for f in rep["findings"]}
    assert rep["summary"]["source_replays"] > 0, rep["summary"]
    assert all(v == "killed" for v, _ in verdicts.values()), verdicts
    print("[cli] S26 a source rebuild keeps the line comment and the line break of a multi-line expression.")


# --- D8/D9: the logic profile, and survivors that guard against a huge limit -----------------------
def section_d8_d9():
    root = project("limits", {
        "g.c": "#include <stddef.h>\n#include <stdint.h>\n"
               "int fits(size_t cap) {\n  return cap > SIZE_MAX - 32 ? 0 : 1;\n}\n"
               "int small(int x) {\n  return x < 10;\n}\n"
               "int below(int x, int y) {\n  return x < y;\n}\n",
        "main.c": "#include <stddef.h>\nint fits(size_t cap);\nint small(int x);\nint below(int x, int y);\n"
                  "int main(void) { return fits(1) == 1 && small(3) == 1 && below(1, 2) == 1 ? 0 : 1; }\n"})
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c g.c -o app", "--test-cmd", "./app", "g.c"])
    rep = json.loads(res.stdout)
    alive = [f for f in rep["findings"] if f["verdict"] in ("input-gap", "assertion-gap", "probed-survivor", "source-survivor")]
    guards = [f for f in alive if f.get("limit_guard_suspect")]
    assert guards and all("SIZE_MAX" in f["original"] for f in guards), [(f["original"], f["rule"]) for f in alive]
    assert any("x < 10" in f["original"] for f in alive) and not any(
        f.get("limit_guard_suspect") for f in alive if "SIZE_MAX" not in f["original"]), alive
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "text", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c g.c -o app", "--test-cmd", "./app", "g.c"])
    assert "limit guard suspect" in res.stdout, res.stdout[-800:]

    def rules_of(args):
        r = run([tmtc, "list", "--dir", root, "--format", "json"] + args + ["g.c"])
        assert r.returncode == 0, r.stderr[-400:]
        return {f["rule"] for f in json.loads(r.stdout)["findings"]}

    assert {"integer-threshold", "comparison-margin"} <= rules_of(["--no-config"])
    logic = rules_of(["--no-config", "--mutators", "logic"])
    assert logic and not logic & {"integer-threshold", "comparison-margin"} and "comparison-boundary" in logic, logic
    with open(os.path.join(root, "tmt.toml"), "w") as f:
        f.write('profile = "logic"\n')
    assert rules_of([]) == logic
    os.remove(os.path.join(root, "tmt.toml"))
    print("[cli] S26 --mutators logic leaves out threshold and margin mutants; huge-limit guards are flagged.")


# --- D4: up to 256 --parse-arg, all of them reach libclang in list and in tmt-cc ----------------
def section_d4():
    gate = " && ".join(f"defined(TMT_P{i})" for i in range(1, 21))
    root = project("parse-args", {
        "p.c": f"#if {gate}\nint seen(int a) {{\n  return a < 3;\n}}\n#endif\nint always(int a) {{\n  return a > 7;\n}}\n",
        "main.c": "int always(int a);\nint main(void) { return always(8) == 1 ? 0 : 1; }\n"})
    pargs = []
    for i in range(1, 21):
        pargs += ["--parse-arg", f"-DTMT_P{i}"]
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json"] + pargs + ["p.c"])
    assert res.returncode == 0, res.stderr[-400:]
    assert {f["fn"] for f in json.loads(res.stdout)["findings"]} == {"seen", "always"}, res.stdout[:400]
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c p.c -o app", "--test-cmd", "./app"] + pargs + ["p.c"])
    fns = {f["fn"] for f in json.loads(res.stdout)["findings"]}
    assert fns == {"seen", "always"}, f"tmt-cc did not get every parse argument: {fns} {res.stderr[-400:]}"
    too_many = []
    for i in range(257):
        too_many += ["--parse-arg", f"-DX{i}"]
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json"] + too_many + ["p.c"])
    assert res.returncode == 1 and "too many parse arguments (maximum 256)" in res.stderr, res.stderr[-300:]
    # A file with a header libclang cannot find: the run ends with a warning saying how to fix it
    with open(os.path.join(root, "h.c"), "w") as f:
        f.write('#include "missing/thing.h"\nint h(int a) {\n  return a < 3;\n}\n')
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json", "h.c"])
    assert "may be missing" in res.stderr and "--parse-arg -I" in res.stderr, res.stderr[-600:]
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json", "--quiet", "h.c"])
    assert "may be missing" not in res.stderr, res.stderr[-300:]
    print("[cli] S26 up to 256 --parse-arg reach list and tmt-cc; parse errors end with a warning.")


# --- D5: instrumented outputs in the project are removed at the end (verification/pict/instrumented_outputs) ---
def section_d5():
    out_rows = rows("instrumented_outputs.tsv")
    groups = {}
    for i, r in enumerate(out_rows):
        groups.setdefault((r["Keep"], r["Outcome"]), []).append((i, r))
    for (keep, outcome), items in sorted(groups.items()):
        tag = f"outs-{keep}-{outcome}"
        root = project(tag, lib_files)
        outside = os.path.join(scratch, tag + "-outside")
        os.makedirs(outside, exist_ok=True)
        os.makedirs(os.path.join(root, "out"), exist_ok=True)
        paths, steps, change = {}, [], []
        for i, r in items:
            base = (os.path.join(root, "out") if r["Where"] == "project" else outside)
            p = os.path.join(base, f"r{i}" + (".o" if r["Kind"] == "object" else ""))
            paths[i] = p
            steps.append(f'$CC -std=c11 -c lib.c -o "{p}"' if r["Kind"] == "object" else f'$CC -std=c11 main.c lib.c -o "{p}"')
            if r["State"] == "rewritten":
                change.append(f'printf x >> "{p}"')
            elif r["State"] == "removed":
                change.append(f'rm -f "{p}"')
            elif r["State"] == "symlink":
                change.append(f'mv "{p}" "{p}.real" && ln -s "{p}.real" "{p}"')
        build = " && ".join(["$CC -std=c11 main.c lib.c -o app"] + steps)
        marker = os.path.join(scratch, tag + ".started")
        first = "if [ ! -f .changed ]; then touch .changed; " + "; ".join(change + ["true"]) + "; fi"
        tail = {"complete": "./app", "baseline-failed": "exit 1", "interrupted": f'touch "{marker}"; sleep 60'}[outcome]
        args = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
                "--build-cmd", build, "--test-cmd", f"{first}; {tail}", "lib.c"]
        if keep == "yes":
            args.append("--keep-instrumented-outputs")
        pr = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if outcome == "interrupted":
            deadline = time.time() + 120
            while not os.path.exists(marker) and time.time() < deadline and pr.poll() is None:
                time.sleep(0.1)
            assert os.path.exists(marker), f"{tag}: never started: {pr.communicate()}"
            pr.send_signal(signal.SIGTERM)
        out_txt, err_txt = pr.communicate(timeout=300)
        want_rc = {"complete": 0, "baseline-failed": 1, "interrupted": 143}[outcome]
        assert pr.returncode == want_rc, f"{tag}: rc={pr.returncode} {err_txt[-600:]}"
        gone = 0 if keep == "yes" else 1  # ./app itself
        for i, r in items:
            p = paths[i]
            if r["Where"] == "project" and r["State"] == "unchanged" and keep == "no":
                assert not os.path.lexists(p), f"{tag} {r}: still there"
                gone += 1
            elif r["State"] == "removed":
                assert not os.path.lexists(p), f"{tag} {r}"
            elif r["State"] == "symlink":
                assert os.path.islink(p) and os.path.isfile(p + ".real"), f"{tag} {r}"
            else:
                assert os.path.isfile(p) and not os.path.islink(p), f"{tag} {r}: removed {err_txt[-400:]}"
        app = os.path.join(root, "app")
        if keep == "no":
            assert not os.path.exists(app), f"{tag}: app still there"
            assert f"removed {gone} instrumented build output" in err_txt, f"{tag}: {err_txt[-600:]}"
            assert "still instrumented" not in err_txt, err_txt[-400:]
        else:
            assert os.path.isfile(app)
            assert "still instrumented" in err_txt and "app" in err_txt, f"{tag}: {err_txt[-600:]}"
            assert "removed" not in err_txt.split("still instrumented")[0][-200:], err_txt[-400:]
        # Outputs outside the project are never touched
        for i, r in items:
            if r["Where"] == "outside" and r["State"] in ("unchanged", "rewritten"):
                assert os.path.isfile(paths[i])
    # The toml key keeps them too, and the removal says nothing under --quiet
    root = project("outs-toml", lib_files)
    with open(os.path.join(root, "tmt.toml"), "w") as f:
        f.write('keep_instrumented_outputs = true\n')
    res = run([tmtc, "analyze", "--dir", root, "--format", "json", "--quiet", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"])
    assert res.returncode == 0 and os.path.isfile(os.path.join(root, "app")) and "still instrumented" in res.stderr, res.stderr[-400:]
    os.remove(os.path.join(root, "tmt.toml"))
    res = run([tmtc, "analyze", "--dir", root, "--format", "json", "--quiet", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"])
    assert res.returncode == 0 and not os.path.exists(os.path.join(root, "app")) and "removed" not in res.stderr, res.stderr[-400:]
    print("[cli] S26 instrumented outputs in the project are removed at the end unless kept; others are left alone.")


# --- D6: the leftover warning leaves out tmtc's own names and groups names that differ by a random suffix ---
def section_d6():
    root = project("leftover", lib_files)
    base = os.path.join(scratch, "leftover-tmp")
    os.makedirs(base)
    made = ["femu-exec-kp8yd0i2", "femu-exec-xb_7kur_", "tmt.Ab12Cd", "tmt-c-Xy12Zq", "tmt-c-outputs-Qw34Er", "plain.txt"]
    mk = " ".join(f'"{base}/{n}"' for n in made)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
               "--test-cmd", f'[ -e "{base}/plain.txt" ] || touch {mk}; ./app', "lib.c"],
              env=dict(os.environ, TMPDIR=base))
    assert res.returncode == 0, res.stderr[-600:]
    # (another warning may name /tmp, where other processes on the machine work)
    warn = [l for l in res.stderr.splitlines() if f"appeared in {base} " in l]
    assert len(warn) == 1, res.stderr[-800:]
    w = warn[0]
    assert "3 entries appeared in" in w and "femu-exec-* (2)" in w and "plain.txt" in w, w
    assert "tmt." not in w.split("(", 1)[1].split(")")[0] and "tmt-c-" not in w, w
    assert "other processes" in w, w

    def leftover(tag, names, extra_tmp=None):
        """The warning lines for a run whose test leaves names in a TMPDIR of its own (and extra_tmp)."""
        r = project(f"leftover-{tag}", lib_files)
        b = os.path.join(scratch, f"leftover-{tag}-tmp")
        os.makedirs(b)
        paths = [os.path.join(b, n) for n in names] + ([extra_tmp] if extra_tmp else [])
        mk = " ".join(f'"{p}"' for p in paths)
        res = run([tmtc, "analyze", "--dir", r, "--no-config", "--format", "json", "--timeout-as-killed",
                   "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
                   "--test-cmd", f'[ -e "{paths[0]}" ] || touch {mk}; ./app', "lib.c"],
                  env=dict(os.environ, TMPDIR=b))
        assert res.returncode == 0, res.stderr[-600:]
        mine = [l for l in res.stderr.splitlines() if f"appeared in {b} " in l]
        assert len(mine) == 1, res.stderr[-800:]
        return mine[0], res.stderr

    def shown(line):
        return line.split("still there (", 1)[1].split("). ", 1)[0]

    # A random part of 6 and of 12 characters (one marked only by '_'), and a name that is nothing else
    w, _ = leftover("bounds", ["a-Ab12Cd", "a-Zz34Yy", "b-abcdefghij1k", "b-1bcdefghijk", "e-abc_def", "e-xyz_uvw",
                               "ab12cd"])
    assert "7 entries appeared" in w and shown(w) == "a-* (2), ab12cd, b-* (2), e-* (2)", w
    # 13 and 5 characters are not random parts: five names, all shown
    w, _ = leftover("long-short", ["c-abcdefghijk1m", "c-abcdefghijk2m", "d-ab12c", "d-ab34c", "x.txt"])
    assert shown(w) == "c-abcdefghijk1m, c-abcdefghijk2m, d-ab12c, d-ab34c, x.txt", w
    # Without a digit, '_' or capital, or with another character at the end, it is a word, not a random part
    w, _ = leftover("words", ["g-abcdef", "g-uvwxyz", "h-ab12c~", "h-ab34c~"])
    assert shown(w) == "g-abcdef, g-uvwxyz, h-ab12c~, h-ab34c~", w
    # Six groups: five are shown
    w, _ = leftover("six", ["n1.txt", "n2.txt", "n3.txt", "n4.txt", "n5.txt", "n6.txt"])
    assert shown(w) == "n1.txt, n2.txt, n3.txt, n4.txt, n5.txt, ...", w
    # One entry; and one left in /tmp is named there too
    # (named to sort first: other processes on the machine may leave many entries there)
    probe = os.path.realpath("/tmp") + f"/000-tmt-s26-probe-{os.getpid()}.txt"
    try:
        w, err = leftover("one", ["solo.txt"], probe)
        assert "1 entry appeared in" in w and "is still there (solo.txt)" in w, w
        tmp_warn = [l for l in err.splitlines() if f"appeared in {os.path.realpath('/tmp')} " in l]
        assert len(tmp_warn) == 1 and os.path.basename(probe) in tmp_warn[0], err[-800:]
    finally:
        if os.path.exists(probe):
            os.remove(probe)
    print("[cli] S26 the leftover warning leaves out tmtc's own names, groups random suffixes, and names other processes.")



only = {t for t in os.environ.get("S26_ONLY", "").split(",") if t}
for tag, fn in (("D1", section_d1), ("D2", section_d2), ("D3", section_d3), ("D8/D9", section_d8_d9), ("D4", section_d4), ("D5", section_d5), ("D6", section_d6)):
    if not only or any(t in only for t in tag.split("/")):
        fn()
