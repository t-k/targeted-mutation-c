#!/usr/bin/env python3
"""S26: report format choice, baseline interrupts, multi-line source mutants, parse arguments,
instrumented outputs left in the project, the logic profile and limit guards.

Usage: cli_remaining.py <tmtc> <scratch dir> <verification/pict dir>

S26_ONLY=D1,D5 (a comma-separated list of section tags) runs only those sections.
"""
import csv
import hashlib
import json
import re
import os
import platform
import pty
import shlex
import shutil
import signal
import stat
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
            res = run(args)
            return res.returncode, res.stdout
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
        rc = pr.wait(timeout=60)
        os.close(master)
        return rc, b"".join(chunks).decode(errors="replace")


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
        rc, text = stdout_of(args, r["Stdout"] == "tty")
        got = kind_of(text)
        # an empty stdout is no text report: text and JSON name the site, Markdown has its table
        assert rc == 0 and text.strip(), f"format {r}: rc={rc} {text[:300]!r}"
        assert {"json": '"file":"x.c"', "text": "1 sites", "markdown": "| Sites | 1 |"}.get(want, "") in text, \
            f"format {r}: {text[:300]!r}"
        assert got == want, f"format {r}: got {got}"
    # A survivor with || in it keeps the five cells of its Markdown row
    or_proj = project("md-or", {"o.c": "int either(int a, int b) {\n  return a || b;\n}\n",
                                "t.c": "int either(int a, int b);\nint main(void) { return either(1, 1) == 1 ? 0 : 1; }\n"})
    res = run([tmtc, "analyze", "--dir", or_proj, "--no-config", "--format", "markdown", "--mutators", "full",
               "--build-cmd", "$CC -std=c11 o.c t.c -o app", "--test-cmd", "./app", "o.c"])
    assert res.returncode == 2, res.stderr[-600:]
    rows_or = [l for l in res.stdout.splitlines() if l.startswith("| `") and "a \\|\\| b" in l]
    assert rows_or, res.stdout[-1500:]
    # || in the replacement (a && b -> a || b), and an original over two lines (--source-only)
    and_proj = project("md-and", {"o.c": "int both(int a, int b) {\n  return a &&\n         b;\n}\n",
                                  "t.c": "int both(int a, int b);\nint main(void) { return both(1, 1) == 1 ? 0 : 1; }\n"})
    res = run([tmtc, "analyze", "--dir", and_proj, "--no-config", "--format", "markdown", "--source-only",
               "--build-cmd", "$CC -std=c11 o.c t.c -o app", "--test-cmd", "./app", "o.c"])
    assert res.returncode == 2, res.stderr[-600:]
    table = [l for l in res.stdout.splitlines() if l.startswith("| `") and "o.c:" in l]
    assert any("\\|\\|" in l for l in table), res.stdout[-1500:]
    gap_rows = [l for l in res.stdout.splitlines() if "o.c:" in l]
    assert gap_rows == table, res.stdout[-1500:]
    rows_or += table
    for line in rows_or:
        cells = re.split(r"(?<!\\)\|", line)[1:-1]
        assert len(cells) == 5, (line, cells)
    print("[cli] S26 --markdown-summary gives Markdown on a pipe; --format always wins.")


# --- D2: a signal during the baseline is an interrupted run, not a failed baseline ---------------
def section_d2():

    # (stage, signal, exit code, what the stage's command does with the signal, stdout format)
    cases = [("test", signal.SIGTERM, 143, "dies", "json"), ("build", signal.SIGINT, 130, "dies", "json"),
             ("test-trap", signal.SIGTERM, 143, "exits 0", "text"),
             ("build-trap", signal.SIGTERM, 143, "exits 0", "json")]
    for stage, sig, code, reaction, fmt in cases:
        root = project(f"sig-{stage}", lib_files)
        marker = os.path.join(scratch, f"sig-{stage}.started")
        hold = f'touch "{marker}"; sleep 60'
        if reaction == "exits 0":
            # The command traps the signal and exits 0: its step passes and the run goes on
            hold = f"trap 'exit 0' TERM; touch \"{marker}\"; sleep 60 & wait"
        build = "$CC -std=c11 main.c lib.c -o app" + (f"; {hold}" if stage == "build" else "")
        test = (f"{hold}; " if stage.startswith("test") else "") + "./app"
        test_marker = os.path.join(scratch, f"sig-{stage}.test-started")
        if stage == "test-trap":
            test = f"( {hold} ); ./app"
        elif stage == "build-trap":
            # The build's own shell traps it: the build passes, and the test must not start
            build = f"$CC -std=c11 main.c lib.c -o app; {hold}"
            test = f'touch "{test_marker}"; ./app'
        outs = {k: os.path.join(scratch, f"sig-{stage}.{k}") for k in ("json", "jsonl", "sarif", "md", "html")}
        pr = subprocess.Popen([tmtc, "analyze", "--dir", root, "--no-config", "--quiet", "--format", fmt,
                               "--json-out", outs["json"], "--jsonl-out", outs["jsonl"], "--sarif-out", outs["sarif"],
                               "--markdown-out", outs["md"], "--html-out", outs["html"],
                               "--build-cmd", build, "--test-cmd", test, "lib.c"],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        deadline = time.time() + 120
        while not os.path.exists(marker) and time.time() < deadline and pr.poll() is None:
            time.sleep(0.1)
        assert os.path.exists(marker), f"{stage}: never started: {pr.communicate()}"
        pr.send_signal(sig)
        out_txt, err_txt = pr.communicate(timeout=120)
        assert pr.returncode == code, f"{stage}: rc={pr.returncode} {out_txt[:300]} {err_txt[-300:]}"
        if fmt == "json":
            assert json.loads(out_txt)["evaluation"] == "interrupted", out_txt[:300]
        else:
            assert f"Interrupted by signal {int(sig)} (exit {code}): mutants not judged" in out_txt, out_txt[-500:]
        assert json.load(open(outs["json"]))["evaluation"] == "interrupted"
        summary = [s for s in (json.loads(l) for l in open(outs["jsonl"]) if l.strip()) if s.get("type") == "summary"][0]
        assert summary["type"] == "summary" and summary["evaluation"] == "interrupted", summary
        inv = json.load(open(outs["sarif"]))["runs"][0]["invocations"][0]
        assert inv["executionSuccessful"] is False and inv.get("exitSignalNumber") == int(sig), inv
        assert f"**Interrupted by signal {int(sig)} (exit {code})**" in open(outs["md"]).read()
        assert f"<strong>Interrupted by signal {int(sig)} (exit {code})</strong>" in open(outs["html"]).read()
        assert "the run stopped before judging mutants" not in err_txt, err_txt[-300:]
        assert not os.path.exists(test_marker), f"{stage}: a command started after the signal"
    # The outer test shell traps the signal and exits 0 while a traced child dies without .done:
    # the run is interrupted and its mutants unevaluated, not trace errors
    files = dict(lib_files)
    files["waiter.c"] = ("#define _POSIX_C_SOURCE 200809L\n#include <unistd.h>\nint lib_ge(int x);\n"
                         "int main(void) { if (lib_ge(5) != 1) return 1; for (;;) pause(); }\n")
    root = project("sig-trap-child", files)
    marker = os.path.join(scratch, "sig-trap-child.started")
    pr = subprocess.Popen([tmtc, "analyze", "--dir", root, "--no-config", "--quiet", "--format", "json",
                           "--build-cmd", "$CC -std=c11 main.c lib.c -o app && $CC -std=c11 waiter.c lib.c -o waiter",
                           "--test-cmd", f"trap 'exit 0' TERM; ./waiter & sleep 0.5; touch \"{marker}\"; wait; ./app",
                           "lib.c"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + 120
    while not os.path.exists(marker) and time.time() < deadline and pr.poll() is None:
        time.sleep(0.1)
    assert os.path.exists(marker), pr.communicate()
    pr.send_signal(signal.SIGTERM)
    out_txt, err_txt = pr.communicate(timeout=120)
    rep = json.loads(out_txt)
    assert pr.returncode == 143 and rep["evaluation"] == "interrupted", (pr.returncode, out_txt[:400], err_txt[-400:])
    verdicts = {f["verdict"] for f in rep["findings"]}
    assert verdicts == {"unevaluated"}, (verdicts, err_txt[-400:])
    print("[cli] S26 a signal during the baseline build or test ends the run as interrupted (128+N) in every report,"
          " also when the command traps it and exits 0.")


# --- D3: a source rebuild of an expression with a line comment and a line break in it ------------
def section_d3():
    root = project("multiline", {
        "lib.c": "int lib_lt(int x) {\n  return x < // why\n         10;\n}\n"
                 "int lib_and(int a, int b, int c) {\n  return (a // why\n + b) && c;\n}\n",
        "main.c": "int lib_lt(int x);\nint lib_and(int a, int b, int c);\n"
                  "int main(void) { return lib_lt(9) == 1 && lib_lt(10) == 0 && lib_and(1, 0, 1) == 1 &&"
                  " lib_and(0, 0, 1) == 0 && lib_and(1, 0, 0) == 0 && lib_and(-1, 1, 1) == 0 ? 0 : 1; }\n"})
    # Linked into two programs that the test runs both: mutants are judged by rebuilding the source
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
               "--mutators", "full",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app1 && $CC -std=c11 main.c lib.c -o app2",
               "--test-cmd", "./app1 && ./app2", "lib.c"])
    rep = json.loads(res.stdout)
    verdicts = {(f["rule"], f["replacement"]): (f["verdict"], f.get("evidence")) for f in rep["findings"]}
    # Each by name: a rebuild that breaks the comment would make it non-viable, not killed
    for key in (("comparison-boundary", "x <= // why          10"), ("integer-threshold", "x < 11"),
                ("logical-operand", "(!!((a // why  + b)))"), ("logical-op", "((a // why  + b) || c)")):
        assert verdicts.get(key) == ("killed", "source-replay"), (key, verdicts)
    assert all(v == "killed" for v, _ in verdicts.values()), verdicts
    # Flipping the inner && of a && b && c: the source rebuild reads (a || b) && c, as the probe does
    # Both operators of a three-term chain are sites (the outer one was lost when the operator search
    # matched the && inside the left operand). The tests are chosen so that a wrong parse of the
    # rewrite gets another verdict: inner && survives, outer && is killed by all3(0, 0, 1); the outer
    # || written as a || b && c would survive any3(1, 0, 0), (a || b) && c is killed
    root = project("chain", {"c.c": "int all3(int a, int b, int c) {\n  return a && b && c;\n}\n"
                                    "int any3(int a, int b, int c) {\n  return a || b || c;\n}\n",
                             "t.c": "int all3(int a, int b, int c);\nint any3(int a, int b, int c);\n"
                                    "int main(void) { return all3(1, 0, 0) == 0 && all3(1, 1, 1) == 1 && all3(0, 0, 1) == 0"
                                    " && any3(0, 0, 0) == 0 && any3(1, 0, 0) == 1 ? 0 : 1; }\n"})
    expect = {(2, "a&&b"): ("(a || b)", False), (2, "a&&b&&c"): ("((a && b) || (c))", True),
              (5, "a||b"): ("((a) && (b))", True), (5, "a||b||c"): ("((a || b) && (c))", True)}
    seen = {}
    for prof in ("--full", "--source-only"):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", prof, "--rule", "logical-op",
                   "--build-cmd", "$CC -std=c11 c.c t.c -o app", "--test-cmd", "./app", "c.c"])
        rep = json.loads(res.stdout)
        got = {(f["line"], f["original"].replace(" ", "")): (f["replacement"], f["verdict"]) for f in rep["findings"]}
        assert set(got) == set(expect), (prof, got, res.stderr[-400:])
        for key, (repl, killed) in expect.items():
            r, v = got[key]
            assert r == repl and (v == "killed") == killed and v not in ("non-viable", "error", "timeout"), (prof, key, r, v)
        seen[prof] = {k: v == "killed" for k, (_, v) in got.items()}
    assert seen["--full"] == seen["--source-only"], seen
    print("[cli] S26 a source rebuild keeps the line comment and the line break of a multi-line expression.")


# --- D8/D9: the logic profile, and survivors that guard against a huge limit -----------------------
def section_d8_d9():
    root = project("limits", {
        "g.c": "#include <stddef.h>\n#include <stdint.h>\n"
               "int fits(size_t cap) {\n  return cap > SIZE_MAX - 32 ? 0 : 1;\n}\n"
               "int small(int x) {\n  return x < 10;\n}\n"
               "int below(int x, int y) {\n  return x < y;\n}\n"
               "int big(unsigned long long x) {\n  return x < // allocation ceiling\n         2147483648ULL;\n}\n"
               "int noted(int x) {\n  return x < /* not SIZE_MAX */ 10;\n}\n",
        "main.c": "#include <stddef.h>\nint fits(size_t cap);\nint small(int x);\nint below(int x, int y);\n"
                  "int big(unsigned long long x);\nint noted(int x);\n"
                  "int main(void) { return fits(1) == 1 && small(3) == 1 && below(1, 2) == 1 && big(1) == 1"
                  " && noted(3) == 1 ? 0 : 1; }\n"})
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c g.c -o app", "--test-cmd", "./app", "g.c"])
    rep = json.loads(res.stdout)
    alive = [f for f in rep["findings"] if f["verdict"] in ("input-gap", "assertion-gap", "probed-survivor", "source-survivor")]
    guards = [f for f in alive if f.get("limit_guard_suspect")]
    # The limit on the line after a line comment counts; a name in a comment does not
    assert guards and all("SIZE_MAX - 32" in f["original"] or "ceiling" in f["original"] for f in guards), \
        [(f["original"], f["rule"], f.get("limit_guard_suspect")) for f in alive]
    assert any("ceiling" in f["original"] for f in guards), [(f["original"], f["rule"]) for f in alive]
    assert any("not SIZE_MAX" in f["original"] for f in alive), [(f["original"], f["rule"]) for f in alive]
    assert any("x < 10" in f["original"] for f in alive) and not any(
        f.get("limit_guard_suspect") for f in alive if "SIZE_MAX - 32" not in f["original"] and "ceiling" not in f["original"]), alive
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "text", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c g.c -o app", "--test-cmd", "./app", "g.c"])
    assert "limit guard suspect" in res.stdout, res.stdout[-800:]
    # The advice names --mutators logic only for the rules that profile leaves out
    blocks = [b for b in res.stdout.split("\n\n") if "limit guard suspect" in b]
    seen = set()
    for b in blocks:
        rule = b.splitlines()[0].rsplit("(", 1)[1].rstrip(")")
        seen.add(rule)
        assert ("--mutators logic" in b) == (rule in ("integer-threshold", "comparison-margin")), b
    assert "comparison-boundary" in seen and seen & {"integer-threshold", "comparison-margin"}, (seen, res.stdout[-1500:])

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
    # All 256, the last one needed for a site to appear
    gate = " && ".join(f"defined(TMT_P{i})" for i in range(1, 257))
    root = project("parse-args", {
        "p.c": f"#if {gate}\nint seen(int a) {{\n  return a < 3;\n}}\n#endif\nint always(int a) {{\n  return a > 7;\n}}\n",
        "main.c": "int always(int a);\nint main(void) { return always(8) == 1 ? 0 : 1; }\n"})
    pargs = []
    for i in range(1, 257):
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
    # --rule and --exclude-rule: an unknown name and a 17th value are errors, not dropped
    res = run([tmtc, "list", "--dir", root, "--no-config", "--rule", "comparision-margin", "p.c"])
    assert res.returncode == 1 and "unknown rule 'comparision-margin' for --rule" in res.stderr, res.stderr[-300:]
    many = []
    for _ in range(17):
        many += ["--exclude-rule", "comparison-margin"]
    res = run([tmtc, "list", "--dir", root, "--no-config"] + many + ["p.c"])
    assert res.returncode == 1 and "too many --exclude-rule values (maximum 16)" in res.stderr, res.stderr[-300:]
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json", "--rule", "comparison-negation", "p.c"])
    assert res.returncode == 0 and {f["rule"] for f in json.loads(res.stdout)["findings"]} == {"comparison-negation"}, res.stdout[:400]
    # A file with a parse diagnostic but sites, and a rule that selects none: an empty result
    with open(os.path.join(root, "diag.c"), "w") as f:
        f.write('#include "not/there.h"\nint d(int a) {\n  return a < 3;\n}\n')
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json", "--rule", "return-value", "diag.c"])
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["findings"] == [] and rep["summary"]["sites"] >= 1, (res.returncode, res.stdout[:400])
    os.remove(os.path.join(root, "diag.c"))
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

    # -oapp (joined) writes app: that is the output, and an a.out already there is not one
    root = project("outs-joined", lib_files)
    sentinel = os.path.join(root, "a.out")
    with open(sentinel, "w") as f:
        f.write("not built by this run\n")
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -oapp", "--test-cmd", "./app", "lib.c"])
    assert res.returncode == 0, res.stderr[-600:]
    assert open(sentinel).read() == "not built by this run\n", res.stderr[-400:]
    assert not os.path.exists(os.path.join(root, "app")), res.stderr[-400:]
    assert "removed 1 instrumented build output" in res.stderr and "(app)" in res.stderr, res.stderr[-400:]

    # A dry run (-###) writes no object: an object already there is not one of its outputs
    root = project("outs-dry", lib_files)
    with open(os.path.join(root, "lib.o"), "w") as f:
        f.write("an object of another build\n")
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -### -std=c11 -c lib.c -o lib.o 2>/dev/null && $CC -std=c11 main.c lib.c -o app",
               "--test-cmd", "./app", "lib.c"])
    assert res.returncode == 0, res.stderr[-600:]
    assert open(os.path.join(root, "lib.o")).read() == "an object of another build\n", res.stderr[-400:]
    # A plain object, then a dry run, then a link of it: the dry run gives it no sites, and the
    # plain program is left (it holds no instrumented code)
    root = project("outs-dry-link", lib_files)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "/usr/bin/cc -std=c11 -c lib.c -o lib.o && $CC -### -std=c11 -c lib.c -o lib.o 2>/dev/null"
                              " && $CC -std=c11 main.c lib.o -o plain && $CC -std=c11 main.c lib.c -o app",
               "--test-cmd", "./plain && ./app", "lib.c"])
    assert res.returncode in (0, 2), res.stderr[-600:]
    assert os.path.isfile(os.path.join(root, "plain")) and os.path.isfile(os.path.join(root, "lib.o")), res.stderr[-400:]
    assert not os.path.exists(os.path.join(root, "app")), res.stderr[-400:]
    # The same link again under -### writes nothing: the program keeps its manifest, every mutant
    # judged as without it
    def verdicts(case, build):
        root = project("outs-relink-" + case, lib_files)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
                   "--build-cmd", build, "--test-cmd", "./app", "lib.c"])
        assert res.returncode in (0, 2), res.stderr[-600:]
        return sorted((f["replacement"], f["verdict"]) for f in json.loads(res.stdout)["findings"]), res
    plain, _ = verdicts("plain", "$CC -std=c11 main.c lib.c -o app")
    dry, res = verdicts("dry", "$CC -std=c11 main.c lib.c -o app && $CC -### -std=c11 main.c lib.c -o app 2>/dev/null")
    assert dry == plain and not any(v == "unreached" for _, v in dry), (plain, dry, res.stderr[-400:])
    # -object-file-name= is a debug option, not -o: the object is still lib.o and recorded (where
    # the compiler takes the option)
    if subprocess.run(["cc", "-c", "-x", "c", "/dev/null", "-object-file-name=x.o", "-o", "/dev/null"],
                      capture_output=True).returncode == 0:
        root = project("outs-objname", lib_files)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
                   "--build-cmd", "$CC -std=c11 -c lib.c -object-file-name=dbg/lib.o && $CC -std=c11 main.c lib.o -o app",
                   "--test-cmd", "./app", "lib.c"])
        assert res.returncode in (0, 2), res.stderr[-600:]
        assert "removed 2 instrumented build outputs" in res.stderr, res.stderr[-400:]
        assert not os.path.exists(os.path.join(root, "lib.o")), res.stderr[-400:]
    # Outputs named to the linker alone (-Wl,-o,one; -Xlinker -o -Xlinker two): each program keeps
    # its own manifest, and both are removed at the end (or kept)
    two_files = {"one.c": "int one_ge(int x) {\n  return x >= 5;\n}\n",
                 "two.c": "int two_lt(int x) {\n  return x < 3;\n}\n",
                 "m1.c": "int one_ge(int x);\nint main(void) { return one_ge(4) == 0 && one_ge(5) == 1 ? 0 : 1; }\n",
                 "m2.c": "int two_lt(int x);\nint main(void) { return two_lt(2) == 1 && two_lt(3) == 0 ? 0 : 1; }\n"}
    for keep in (False, True):
        root = project("outs-wl-o" + ("-keep" if keep else ""), two_files)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
                   "--build-cmd", "$CC -std=c11 m1.c one.c -Wl,-rpath,/usr/lib,-o,one && "
                                  "$CC -std=c11 m2.c two.c -Xlinker -o -Xlinker two && "
                                  "$CC -std=c11 m2.c two.c -Wl,-o -Wl,three && "
                                  "$CC -std=c11 m2.c two.c -Wl,-o -Xlinker four" +
                                  ("" if sys.platform == "darwin" else " && $CC -std=c11 m2.c two.c -Wl,--output=five"
                                                                     " && $CC -std=c11 m2.c two.c -Wl,-osix") +
                                  # the linker's -o wins over the driver's: one driver name, two programs
                                  " && $CC -std=c11 m1.c one.c -o tmp.out -Wl,-o,seven"
                                  " && $CC -std=c11 m2.c two.c -o tmp.out -Wl,-o,eight",
                   "--test-cmd", "./one && ./two", "one.c", "two.c"] + (["--keep-instrumented-outputs"] if keep else []))
        assert res.returncode in (0, 2), res.stderr[-600:]
        rep = json.loads(res.stdout)
        assert rep["evaluation"] == "complete", (rep.get("error"), res.stderr[-600:])
        files = {f["file"] for f in rep["findings"] if f["verdict"] == "killed"}
        assert files == {"one.c", "two.c"}, (rep["findings"], res.stderr[-600:])
        for prog in ("one", "two", "three", "four", "seven", "eight") + (() if sys.platform == "darwin" else ("five", "six")):
            assert os.path.exists(os.path.join(root, prog)) == keep, (prog, keep, res.stderr[-600:])
    # A build that moves the directory it wrote into: noted as well
    root = project("outs-mvdir", lib_files)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "rm -rf release && mkdir -p build && $CC -std=c11 main.c lib.c -o build/app && mv build release",
               "--test-cmd", "./release/app", "lib.c"])
    assert res.returncode in (0, 2), res.stderr[-600:]
    assert "no longer where the build wrote it (build/app)" in res.stderr, res.stderr[-600:]
    # A build that renames its output: the run says the new name is still instrumented
    root = project("outs-rename", lib_files)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app.tmp && mv app.tmp app",
               "--test-cmd", "./app", "lib.c"])
    assert res.returncode in (0, 2), res.stderr[-600:]
    assert "no longer where the build wrote it (app.tmp)" in res.stderr, res.stderr[-600:]
    # A program of sources outside the targets (a generator) is plain: it is left
    files = dict(lib_files)
    files["gen.c"] = "int main(void) { return 0; }\n"
    root = project("outs-gen", files)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 gen.c -lm -o gen && ./gen && $CC -std=c11 main.c lib.c -o app",
               "--test-cmd", "./app", "lib.c"])
    assert res.returncode == 0, res.stderr[-600:]
    assert os.path.isfile(os.path.join(root, "gen")), res.stderr[-400:]
    assert not os.path.exists(os.path.join(root, "app")), res.stderr[-400:]
    # -obj.o is -o bj.o to clang: that object is the output (and no lib.o is made beside it)
    root = project("outs-obj", lib_files)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 -c lib.c -obj.o && $CC -std=c11 main.c bj.o -o app",
               "--test-cmd", "./app", "lib.c"])
    assert res.returncode == 0, res.stderr[-600:]
    assert not os.path.exists(os.path.join(root, "bj.o")) and not os.path.exists(os.path.join(root, "lib.o")), \
        (os.listdir(root), res.stderr[-400:])
    assert "removed 2 instrumented build outputs" in res.stderr, res.stderr[-400:]

    # A build directory moved out of the project and linked back: what it holds is not removed
    root = project("outs-moved", lib_files)
    stage = os.path.join(scratch, "outs-moved-stage")
    move = f'if [ ! -L build ]; then mv build "{stage}" && ln -s "{stage}" build; fi'
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "mkdir -p build && $CC -std=c11 main.c lib.c -o build/app",
               "--test-cmd", f"{move}; ./build/app", "lib.c"])
    assert res.returncode == 0, res.stderr[-600:]
    assert os.path.isfile(os.path.join(stage, "app")), res.stderr[-400:]

    # A TMPDIR in the project: the log of outputs is not put there, so a checkpoint still matches
    root = project("outs-ckpt", lib_files)
    os.makedirs(os.path.join(root, "tmp"))
    work = os.path.join(scratch, "outs-ckpt-work")
    ckpt = os.path.join(scratch, "outs-ckpt.jsonl")
    for attempt in (1, 2):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
                   "--work-dir", work, "--checkpoint", ckpt,
                   "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"],
                  env=dict(os.environ, TMPDIR=os.path.join(root, "tmp")))
        assert res.returncode == 0 and "fingerprint mismatch" not in res.stderr, (attempt, res.stderr[-600:])
    # The same through a link in the project to a TMPDIR outside it (the digest follows the link)
    root = project("outs-ckpt-link", lib_files)
    linked_tmp = os.path.join(scratch, "outs-ckpt-link-tmp")
    os.makedirs(linked_tmp)
    os.symlink(linked_tmp, os.path.join(root, "tmp"))
    ckpt = os.path.join(scratch, "outs-ckpt-link.jsonl")
    for attempt in (1, 2):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
                   "--work-dir", work + "-link", "--checkpoint", ckpt,
                   "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"],
                  env=dict(os.environ, TMPDIR=os.path.join(root, "tmp")))
        assert res.returncode == 0 and "fingerprint mismatch" not in res.stderr, ("link", attempt, res.stderr[-600:])
    print("[cli] S26 instrumented outputs in the project are removed at the end unless kept; others are left alone.")


# --- D6: the leftover warning leaves out tmtc's own names and groups names that differ by a random suffix ---
def section_d6():
    root = project("leftover", lib_files)
    base = os.path.join(scratch, "leftover-tmp")
    os.makedirs(base)
    made = ["femu-exec-kp8yd0i2", "femu-exec-xb_7kur_", "tmt.Ab12Cd", "tmt-c-Xy12Zq", "tmt-c-outputs-Qw34Er", "tmt-baseline-Kl89Rs", "plain.txt"]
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
    assert "Any program running at the same time may have made them" in w and "cannot tell which" in w, w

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
    # Python's mkdtemp: 8 characters that may hold '_' ("x_ab12cd" is one random part, not "ab12cd")
    w, _ = leftover("python", ["femu-exec-x_ab12cd", "femu-exec-y_ef34gh"])
    assert shown(w) == "femu-exec-* (2)", w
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



# --- D13: one analyze at a time in a project ----------------------------------------------------------
def section_d13():
    root = project("lock", lib_files)
    marker = os.path.join(scratch, "lock.started")
    daemon_pid = os.path.join(scratch, "lock.daemon")
    # The first run's test leaves a daemon of its own session behind: it must not hold the lock
    daemon = ('python3 -c "import os, sys, time; os.fork() and sys.exit(0); os.setsid(); '
              f'open(\'{daemon_pid}\', \'w\').write(str(os.getpid())); time.sleep(60)" < /dev/null > /dev/null 2>&1')
    first = subprocess.Popen([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
                              "--timeout-as-killed", "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
                              "--test-cmd", f'if [ ! -f "{marker}" ]; then {daemon}; touch "{marker}"; sleep 3; fi; ./app',
                              "lib.c"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        deadline = time.time() + 120
        while not os.path.exists(marker) and time.time() < deadline and first.poll() is None:
            time.sleep(0.1)
        assert os.path.exists(marker), first.communicate()
        res = run([tmtc, "analyze", "--dir", root + "/.", "--no-config", "--format", "json", "--quiet",
                   "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"])
        assert res.returncode == 1, res.stderr[-600:]
        assert f"another tmtc analyze (pid {first.pid}) is running in" in res.stderr, res.stderr[-600:]
        assert "worktree of its own" in res.stderr, res.stderr[-600:]
        # --report-only builds and tests too: it is stopped as well
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--report-only",
                   "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"])
        assert res.returncode == 1 and "another tmtc analyze" in res.stderr, res.stderr[-600:]
        # The report of the refused run is a clean baseline failure (its counts all zero)
        rep = json.loads(res.stdout)
        assert rep["evaluation"] == "baseline-failed" and rep["summary"]["mutants_total"] == 0 and \
            rep["summary"]["sites"] == 0 and rep["summary"]["killed"] == 0, res.stdout[:400]
        # --allow-concurrent-runs takes no lock (a run of its own with another output)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
                   "--allow-concurrent-runs", "--build-cmd", "$CC -std=c11 main.c lib.c -o app2",
                   "--test-cmd", "./app2", "lib.c"])
        assert res.returncode == 0, res.stderr[-600:]
        out, err = first.communicate(timeout=300)
        assert first.returncode == 0, err[-600:]
        # The daemon is still there; a new run starts
        pid = int(open(daemon_pid).read())
        os.kill(pid, 0)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
                   "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"])
        assert res.returncode == 0, res.stderr[-600:]
    finally:
        if first.poll() is None:
            first.kill()
        if os.path.exists(daemon_pid):
            try:
                os.kill(int(open(daemon_pid).read()), signal.SIGTERM)
            except ProcessLookupError:
                pass
    # The lock file is removed when the run ends (one per project path would pile up in /tmp)
    lock_path = "/tmp/tmt-c-lock-%d-%s" % (os.getuid(), hashlib.sha256(os.path.realpath(root).encode()).hexdigest()[:16])
    assert not os.path.exists(lock_path), lock_path
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"])
    assert res.returncode in (0, 2) and not os.path.exists(lock_path), (res.returncode, res.stderr[-400:])
    print("[cli] S26 a second analyze in the same project stops with the first one's pid; a daemon a test left does not hold the lock.")


# --- D14: a traced program started by another and stopped with a signal leaves no .done --------------
def section_d14():
    files = dict(lib_files)
    # child: uses the library, says it is ready, then waits to be stopped
    files["child.c"] = ("#define _POSIX_C_SOURCE 200809L\n#include <stdio.h>\n#include <unistd.h>\nint lib_lt(int x);\n"
                        "int only_child(int x);\n"
                        "int main(void) { int ok = lib_lt(3) == 1 && only_child(7) == 1 && only_child(6) == 0; printf(\"%d\\n\", ok); fflush(stdout);"
                        " for (;;) pause(); }\n")
    # parent: starts the child (fork + exec), reads its answer, stops it with SIGTERM, checks it
    files["parent.c"] = ("#define _POSIX_C_SOURCE 200809L\n#include <signal.h>\n#include <stdio.h>\n#include <sys/wait.h>\n#include <unistd.h>\n"
                         "int lib_lt(int x);\n"
                         "int main(void) { int fd[2]; if (pipe(fd) != 0) return 2; pid_t p = fork();"
                         " if (p == 0) { dup2(fd[1], 1); close(fd[0]); execl(\"./child\", \"child\", (char *)0); _exit(127); }"
                         " close(fd[1]); char c = 0; if (read(fd[0], &c, 1) != 1) return 3;"
                         " kill(p, SIGTERM); int st; waitpid(p, &st, 0);"
                         " return c == '1' && lib_lt(10) == 0 ? 0 : 1; }\n")
    files["lib.c"] = "int lib_lt(int x) {\n  return x < 10;\n}\n"
    # A site only the child has: its mutants are judged through the child's trace
    files["only.c"] = "int only_child(int x) {\n  return x >= 7;\n}\n"
    root = project("exec-child", files)
    build = "$CC -std=c11 child.c lib.c only.c -o child && $CC -std=c11 parent.c lib.c -o parent"
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", build, "--test-cmd", "./parent", "lib.c", "only.c"])
    assert res.returncode in (0, 2), res.stderr[-800:]
    rep = json.loads(res.stdout)
    assert rep["evaluation"] == "complete" and rep["summary"]["incomplete"] == 0, (rep["summary"], res.stderr[-800:])
    assert "1 started by a traced process" in res.stderr, res.stderr[-800:]
    assert any(f["verdict"] == "killed" for f in rep["findings"]), rep["findings"]
    child_only = [f for f in rep["findings"] if f["file"] == "only.c"]
    assert child_only and all(f["verdict"] == "killed" for f in child_only), child_only
    assert all(f.get("evidence") == "replayed" for f in child_only), child_only
    # Started by the test command itself and stopped there: the trace is incomplete, and the
    # message names the program
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", build,
               "--test-cmd", "./child > out.txt & while [ ! -s out.txt ]; do sleep 0.05; done; kill $!; wait; true",
               "lib.c"])
    assert res.returncode == 3, res.stderr[-800:]
    detail = json.loads(res.stdout)["findings"][0].get("detail", "")
    assert "no .done from child (pid " in detail, detail
    # The same per test file: the name is kept there too
    os.makedirs(os.path.join(root, "tests"), exist_ok=True)
    with open(os.path.join(root, "tests", "one.t"), "w") as f:
        f.write("x\n")
    stop = "rm -f out.txt; ./child > out.txt & while [ ! -s out.txt ]; do sleep 0.05; done; kill $!; wait; true"
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", build, "--test-cmd", stop, "--test-files", "tests/*.t", "--test-file-cmd", stop, "lib.c"])
    assert res.returncode == 3, res.stderr[-800:]
    detail = json.loads(res.stdout)["findings"][0].get("detail", "")
    assert "no .done from child (pid " in detail, detail
    print("[cli] S26 a program a traced program started and stopped with a signal does not spoil the trace;"
          " one the test command started is named.")



# --- D15: a project header named like the runtime's; the first compile error is reported ----------
def section_d15():
    files = {"tmt_c_rt.h": "#ifndef TMT_C_RT_H\n#define TMT_C_RT_H\n#define PROJECT_LIMIT 5\n#endif\n",
             "lib.c": "#include \"tmt_c_rt.h\"\nint lib_ge(int x) {\n  return x >= PROJECT_LIMIT;\n}\n",
             "main.c": lib_files["main.c"]}
    # (its guard is the one the runtime header had); a compile and link at once, and -c then a link
    for build in ("$CC -std=c11 -I. main.c lib.c -o app", "$CC -std=c11 -I. -c lib.c && $CC -std=c11 main.c lib.o -o app"):
        root = project("rt-header-clash-" + str(len(build)), files)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
                   "--build-cmd", build, "--test-cmd", "./app", "lib.c"])
        assert res.returncode == 0, res.stderr[-800:]
        rep = json.loads(res.stdout)
        assert rep["evaluation"] == "complete" and rep["summary"]["killed"] >= 3, (rep["summary"], res.stderr[-600:])
    # A macro that only the instrumented code meets: the reason quotes the compiler
    root = project("rt-compile-error", lib_files)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 -Dtmt_rt_register_build=+ main.c lib.c -o app", "--test-cmd", "./app",
               "lib.c"])
    assert res.returncode == 3, res.stderr[-800:]
    # the compiler's own line, on the line of the reason (not a later line of tmtc's; GCC names
    # <command-line> for a -D macro)
    assert re.search(r"first: lib\.c\s+instrumented-compile-failed: [^\n]*error:", res.stderr), \
        res.stderr[-800:]
    # A compiler (launcher) whose last line has no line break: still quoted
    root = project("rt-compile-error-eof", lib_files)
    shim = os.path.join(root, "shim-cc")
    real = "/usr/bin/clang" if sys.platform == "darwin" else "cc"
    with open(shim, "w") as f:
        f.write("#!/bin/sh\nfor a in \"$@\"; do case \"$a\" in */inst/tu_*) printf 'shim: error: no line break' >&2; exit 1;; esac; done\n"
                f"exec {real} \"$@\"\n")
    os.chmod(shim, 0o755)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--timeout-as-killed",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c"],
              env=dict(os.environ, TMT_REAL_CC=shim))
    assert res.returncode == 3, res.stderr[-800:]
    assert "instrumented-compile-failed: shim: error: no line break" in res.stderr, res.stderr[-800:]
    print("[cli] S26 a project header named tmt_c_rt.h is its own; a failed instrumented compile quotes the compiler.")



# --- D17: a baseline step that runs out of time names its limit and how to raise it -------------
def section_d17():
    root = project("time-limits", lib_files)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--baseline-timeout", "1",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "sleep 5; ./app", "lib.c"])
    err = json.loads(res.stdout).get("error", "")
    assert res.returncode == 1 and "time limit of 1 s (raise it with --baseline-timeout <SEC> or baseline_timeout" in err, \
        (res.returncode, err)
    # The build's limit, from tmt.toml
    with open(os.path.join(root, "tmt.toml"), "w") as f:
        f.write('build_cmd = "sleep 5; $CC -std=c11 main.c lib.c -o app"\ntest_cmd = "./app"\nbuild_timeout = 1\n')
    res = run([tmtc, "analyze", "--dir", root, "--format", "json", "lib.c"])
    err = json.loads(res.stdout).get("error", "")
    assert res.returncode == 1 and "time limit of 1 s (raise it with --build-timeout <SEC> or build_timeout" in err, \
        (res.returncode, err)
    # A test that fails in time says nothing about limits
    os.remove(os.path.join(root, "tmt.toml"))
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "false", "lib.c"])
    err = json.loads(res.stdout).get("error", "")
    assert res.returncode == 1 and "time limit" not in err, err
    # An option of the other TMT tools that changes nothing here is accepted with a note
    res = run([tmtc, "list", "--dir", root, "--no-config", "--no-weakened-tests", "--timeout-recheck", "none", "lib.c"])
    assert res.returncode == 0 and "--no-weakened-tests, --timeout-recheck are accepted for parity" in res.stderr, res.stderr[-300:]
    print("[cli] S26 a baseline build or test that runs out of time names its limit and how to raise it.")



# --- D19: the driver's --output / --output= name the output as -o does ----------------------------
def section_d19():
    root = project("long-output", lib_files)
    build = ("$CC -std=c11 -c lib.c --output=custom.o && $CC -std=c11 -c main.c --output mainx.o && "
             "$CC custom.o mainx.o --output=app1 && $CC custom.o mainx.o --output app2")
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", build, "--test-cmd", "./app1 && ./app2", "lib.c"])
    rep = json.loads(res.stdout)
    assert res.returncode in (0, 2) and rep["summary"]["incomplete"] == 0 and rep["findings"], (res.returncode, res.stderr[-600:])
    # The object kept its name (tmt-cc added no -o lib.o after it), and both programs were removed
    for name in ("custom.o", "app1", "app2", "lib.o"):
        assert not os.path.exists(os.path.join(root, name)), (name, os.listdir(root), res.stderr[-400:])
    assert "custom.o" in res.stderr and "app1" in res.stderr and "app2" in res.stderr, res.stderr[-400:]
    print("[cli] S26 the compiler driver's --output and --output= name the output as -o does.")



# --- D20: a source rebuild that runs out of time is no verdict, not a mutant that did not compile -----
def section_d20():
    root = project("slow-copy", lib_files)
    slow_in_copy = 'case "$PWD" in */iso-*) sleep 4;; esac; $CC -std=c11 main.c lib.c -o app'
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only", "--build-timeout", "1",
               "--build-cmd", slow_in_copy, "--test-cmd", "./app", "lib.c"])
    rep = json.loads(res.stdout)
    verdicts = {f["verdict"] for f in rep["findings"]}
    assert res.returncode == 3 and rep["summary"]["incomplete"] > 0 and "non-viable" not in verdicts, \
        (res.returncode, rep["summary"], verdicts)
    assert any("time limit of 1 s (raise it with --build-timeout" in (f.get("detail") or "") for f in rep["findings"]), \
        [f.get("detail") for f in rep["findings"]]
    # The copy check (with clone_exclude) names the limit too, and does not blame the excluded path alone
    os.makedirs(os.path.join(root, "unused"), exist_ok=True)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only", "--build-timeout", "1",
               "--clone-exclude", "unused", "--build-cmd", slow_in_copy, "--test-cmd", "./app", "lib.c"])
    err = json.loads(res.stdout).get("error", "")
    assert res.returncode == 1 and "time limit of 1 s (raise it with --build-timeout" in err, (res.returncode, err)
    # A copy whose tests run out of time, with --timeout-as-killed: the limit, not a failing test
    slow_test = 'case "$PWD" in */iso-*) sleep 20;; esac; ./app'
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only", "--timeout", "1",
               "--timeout-as-killed", "--clone-exclude", "unused", "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
               "--test-cmd", slow_test, "lib.c"])
    err = json.loads(res.stdout).get("error", "")
    assert res.returncode == 1 and "the tests ran past their time limit of" in err and "--timeout <SEC>" in err, \
        (res.returncode, err)
    # A rebuild out of time on a loaded machine is tried again when the run resumes from its checkpoint
    ckpt = os.path.join(scratch, "slow-copy.ckpt")
    flag = os.path.join(scratch, "slow-copy.flag")  # outside the project, whose contents the checkpoint keys
    open(flag, "w").close()
    transient = f'case "$PWD" in */iso-*) [ -e "{flag}" ] && sleep 4;; esac; $CC -std=c11 main.c lib.c -o app'
    args = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only", "--build-timeout", "1",
            "--checkpoint", ckpt, "--build-cmd", transient, "--test-cmd", "./app", "lib.c"]
    first = json.loads(run(args).stdout)
    assert first["summary"]["incomplete"] > 0, first["summary"]
    os.remove(flag)
    res = run(args)
    second = json.loads(res.stdout)
    assert res.returncode in (0, 2) and second["summary"]["incomplete"] == 0 and second["summary"]["killed"] > 0, \
        (res.returncode, second["summary"], res.stderr[-400:])
    print("[cli] S26 a source rebuild or copy check that runs out of time names the limit and leaves the run incomplete.")



# --- D21: logical chains: probe size, a rewrite that does not fit, a line splice --------------------
def section_d21():
    # A 15-term guard: each operand is written once in the probe (3^14 copies before)
    terms = " && ".join(f"x[{i}] > 0" for i in range(15))
    root = project("guard15", {"g.c": "int guard(const int *x) {\n  return " + terms + ";\n}\n",
                               "t.c": "int guard(const int *x);\nint main(void) { int a[15] = {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1};"
                                      " return guard(a) == 1 ? 0 : 1; }\n"})
    work = os.path.join(scratch, "guard15-work")
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--full", "--work-dir", work,
               "--rule", "logical-op", "--build-cmd", "$CC -std=c11 g.c t.c -o app", "--test-cmd", "./app", "g.c"])
    rep_ = json.loads(res.stdout)
    assert rep_["summary"]["incomplete"] == 0 and rep_["summary"]["mutants_total"] == 14, (rep_["summary"], res.stderr[-400:])
    sizes = [os.path.getsize(os.path.join(dp, f)) for dp, _, fs in os.walk(work) for f in fs if f.startswith("tu_") and f.endswith(".c")]
    assert sizes and max(sizes) < 64 * 1024, sizes
    # An outer || whose parenthesized rewrite does not fit the record: the source rewrite is refused
    # (non-viable), never a || b && c, which reads another expression and survives any3(1, 0, 0)
    body = "(a" + " " * (254 - len("(a) || b || c")) + ") || b || c"
    assert len(body) == 254, len(body)
    root = project("long-or", {"c.c": "int any3(int a, int b, int c) {\n  return " + body + ";\n}\n",
                               "t.c": "int any3(int a, int b, int c);\n"
                                      "int main(void) { return any3(0, 0, 0) == 0 && any3(1, 0, 0) == 1 ? 0 : 1; }\n"})
    for prof in ("--full", "--source-only"):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", prof, "--rule", "logical-op",
                   "--build-cmd", "$CC -std=c11 c.c t.c -o app", "--test-cmd", "./app", "c.c"])
        outer = [f for f in json.loads(res.stdout)["findings"] if f["original"].count("||") == 2]
        assert len(outer) == 1 and outer[0]["verdict"] in ("killed", "non-viable"), (prof, outer)
    # A line splice in the expression: the rewrite from the build's record keeps it, so the probe and
    # the source rebuild of --audit agree
    root = project("splice", {"c.c": "int both(int a, int b) {\n  return a && \\\n         b;\n}\n",
                              "t.c": "int both(int a, int b);\nint main(void) { return both(1, 1) == 1 ? 0 : 1; }\n"})
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--full", "--audit", "5",
               "--rule", "logical-op", "--build-cmd", "$CC -std=c11 c.c t.c -o app", "--test-cmd", "./app", "c.c"])
    rep_ = json.loads(res.stdout)
    assert rep_["evaluation"] == "complete" and all(f["verdict"] != "audit-disagreement" for f in rep_["findings"]), \
        (rep_["evaluation"], [(f["replacement"], f["verdict"], f.get("detail")) for f in rep_["findings"]])
    print("[cli] S26 logical chains: the probe writes each operand once; a rewrite that does not fit or crosses a splice stays right.")


# --- D22: code in a static archive is judged, and the archive is removed with the objects -----------
def section_d22():
    root = project("archive", {"foo.c": "int lt(int a, int b) { return a < b; }\n",
                               "main.c": "int lt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n",
                               "Makefile": "app: main.c libfoo.a\n\t$(CC) main.c -L. -lfoo -o app\n"
                                           "libfoo.a: foo.c\n\t$(CC) -c foo.c -o foo.o && ar rcs libfoo.a foo.o\n"})
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", 'make CC="$CC"', "--test-cmd", "./app", "foo.c"])
    rep_ = json.loads(res.stdout)
    assert rep_["summary"]["sites"] >= 1 and rep_["summary"]["killed"] >= 1 and rep_["summary"]["incomplete"] == 0, \
        (rep_["summary"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "libfoo.a")), os.listdir(root)
    # The next plain build makes the archive again from the source and links
    plain = subprocess.run("make && ./app", shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr

    def judged(name, build, expect_gone=("libfoo.a",), extra=()):
        r = os.path.join(scratch, name)
        if not os.path.isdir(r):
            r = project(name, {"foo.c": "int lt(int a, int b) { return a < b; }\n",
                               "main.c": "int lt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n"})
        res = run([tmtc, "analyze", "--dir", r, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", "./app", "foo.c"])
        rp = json.loads(res.stdout)
        for g in expect_gone:
            assert not os.path.exists(os.path.join(r, g)), (name, g, os.listdir(r))
        return r, rp, res
    # A link of archives alone gets the runtime and the archive's sites
    _, rp, res = judged("archive-only", "$CC -c foo.c -o foo.o && $CC -c main.c -o main.o && ar rcs libfoo.a foo.o && "
                                        "ar rcs libmain.a main.o && $CC -o app libmain.a libfoo.a")
    assert rp["summary"]["sites"] >= 1 and rp["summary"]["killed"] >= 1 and rp["summary"]["incomplete"] == 0, (rp["summary"], [(m["verdict"], m.get("detail")) for m in rp["findings"]], res.stderr)
    # A link that fails after the archive was made: the archive is removed all the same
    judged("archive-failed-link", "$CC -c foo.c -o foo.o && ar rcs libfoo.a foo.o && $CC main.c -L. -lfoo -lnosuchlib -o app")
    # Clang LTO: the members are bitcode, where the marker is not spelled out
    cc_ver = subprocess.run(os.environ.get("CC", "cc") + " --version", shell=True, capture_output=True, text=True).stdout
    if "clang" in cc_ver and sys.platform == "darwin":
        _, rp, res = judged("archive-lto", "$CC -flto -c foo.c -o foo.o && ar rcs libfoo.a foo.o && $CC -flto main.c -L. -lfoo -o app")
        assert rp["summary"]["sites"] >= 1 and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    # -Wl,-Bstatic takes the archive although a shared library sits beside it (GNU ld)
    if sys.platform.startswith("linux"):
        _, rp, res = judged("archive-bstatic", "cc -shared -fPIC foo.c -o libfoo.so && $CC -c foo.c -o foo.o && "
                                               "ar rcs libfoo.a foo.o && $CC main.c -L. -Wl,-Bstatic -lfoo -Wl,-Bdynamic -o app")
        assert rp["summary"]["sites"] >= 1 and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    # A checkpoint of an archive project matches on the next run (the archive's bytes are the build's)
    ckpt = os.path.join(scratch, "archive.ckpt")
    for _ in range(2):
        _, rp, res = judged("archive-ckpt", "$CC -c foo.c -o foo.o && ar rcs libfoo.a foo.o && $CC main.c -L. -lfoo -o app",
                            extra=("--checkpoint", ckpt))
        assert res.returncode in (0, 2) and rp["summary"]["incomplete"] == 0, (res.returncode, res.stderr[-400:])
    # A compiler killed under make (make exits 2) is no verdict, not a mutant that did not compile
    r = project("make-killed", {"foo.c": "int lt(int a, int b) { return a < b; }\n",
                                "main.c": "int lt(int, int);\nint main(void) { return lt(1, 2) ? 0 : 1; }\n",
                                "Makefile": "app: main.c foo.c\n\tcase \"$$PWD\" in */iso-*) kill -9 $$$$;; esac; $(CC) main.c foo.c -o app\n"})
    res = run([tmtc, "analyze", "--dir", r, "--no-config", "--format", "json", "--source-only",
               "--build-cmd", 'make CC="$CC"', "--test-cmd", "./app", "foo.c"])
    verdicts = {f["verdict"] for f in json.loads(res.stdout)["findings"]}
    assert "non-viable" not in verdicts and "error" in verdicts, (verdicts, res.stderr[-400:])
    print("[cli] S26 code in a static archive is judged, and the instrumented archive is removed.")



# --- D23: a comparison right after a keyword (return(a) < b): the probe and the rewrites stay apart from it, and
#     --audit rebuilds a margin mutant in the form the probe runs -----------------------------------
def section_d23():
    root = project("audit-margin", {"c.c": "int below(unsigned a, unsigned b) {\n  return(a) < b;\n}\n",
                                    "t.c": "#include <limits.h>\nint below(unsigned a, unsigned b);\n"
                                           "int main(void) { return below(0u, UINT_MAX) == 1 ? 0 : 1; }\n"})
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--audit", "20",
               "--rule", "comparison-margin", "--build-cmd", "$CC -std=c11 c.c t.c -o app", "--test-cmd", "./app", "c.c"])
    rp = json.loads(res.stdout)
    assert rp["findings"] and all(f["verdict"] != "audit-disagreement" for f in rp["findings"]), \
        [(f["replacement"], f["verdict"], f.get("detail")) for f in rp["findings"]]
    assert rp["evaluation"] == "complete", (rp["evaluation"], res.stderr[-400:])
    print("[cli] S26 return(a) < b is instrumented and rewritten apart from the keyword; --audit agrees on its margins.")



# --- D24: archives behind -Wl, stripped members, prebuilt archives; a signal under make -j -----------
def section_d24():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "main.c": "int lt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n"}
    # -lfoo inside -Wl,...: a link of a plain archive and the instrumented one
    root = project("wl-archive", lib)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", "$CC -c foo.c -o foo.o && cc -c main.c -o main.o && ar rcs libfoo.a foo.o && "
                              "ar rcs libmain.a main.o && $CC -o app libmain.a -L. -Wl,-lfoo", "--test-cmd", "./app", "foo.c"])
    rp = json.loads(res.stdout)
    assert rp["summary"]["sites"] >= 1 and rp["summary"]["killed"] >= 1 and rp["summary"]["incomplete"] == 0, \
        (rp["summary"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "libfoo.a")), os.listdir(root)
    # A member stripped after compiling: its sites cannot be known, so the run is incomplete
    root = project("stripped-archive", dict(lib, **{"bar.c": "int gt(int a, int b) { return a > b; }\n",
                                                    "main.c": "int lt(int, int);\nint gt(int, int);\n"
                                                              "int main(void) { return lt(1, 2) && gt(2, 1) ? 0 : 1; }\n"}))
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", "$CC -g -c foo.c -o foo.o && ar rcs libfoo.a foo.o && strip -S libfoo.a && "
                              "$CC main.c bar.c -L. -lfoo -o app", "--test-cmd", "./app", "foo.c", "bar.c"])
    rp = json.loads(res.stdout)
    assert res.returncode == 3 and rp["evaluation"] == "incomplete" and "SHA-256 mismatch" in res.stderr, \
        (res.returncode, rp["evaluation"], res.stderr[-400:])
    # A prebuilt archive is an input of the checkpoint: replacing it is a mismatch, not old verdicts
    root = project("prebuilt-archive", {"c.c": "int lt3(int a) { return a < 3; }\n",
                                        "t.c": "int lt3(int);\nint fixture_value(void);\n"
                                               "int main(void) { return lt3(fixture_value()) && !lt3(3) ? 0 : 1; }\n"})
    vendor = os.path.join(root, "vendor")
    os.makedirs(vendor)
    fix_src = os.path.join(scratch, "fix.c")  # outside the project: only the archive changes there
    with open(fix_src, "w") as f:
        f.write("int fixture_value(void) { return 1; }\n")
    subprocess.run(f"cc -c {fix_src} -o fix.o && ar rcs libfixture.a fix.o && rm fix.o", shell=True, cwd=vendor, check=True)
    ckpt = os.path.join(scratch, "prebuilt.ckpt")
    args = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--checkpoint", ckpt,
            "--build-cmd", "$CC c.c t.c -Lvendor -lfixture -o app", "--test-cmd", "./app", "c.c"]
    res = run(args)
    assert res.returncode in (0, 2), res.stderr[-400:]
    res = run(args)
    assert res.returncode in (0, 2), ("an unchanged project resumes", res.stderr[-400:])
    with open(fix_src, "w") as f:
        f.write("int fixture_value(void) { return 2; }\n")
    subprocess.run(f"cc -c {fix_src} -o fix.o && ar rcs libfixture.a fix.o && rm fix.o", shell=True, cwd=vendor, check=True)
    res = run(args)
    assert res.returncode == 1 and "fingerprint mismatch" in res.stderr, (res.returncode, res.stderr[-400:])
    # A compiler killed under make -j while another job prints more than the kept tail
    root = project("make-j-killed", dict(lib, Makefile=(
        "app: a b main.c foo.c\n\t$(CC) main.c foo.c -o app\n"
        "a:\n\t@case \"$$PWD\" in */iso-*) kill -9 $$$$;; esac; true\n"
        "b:\n\t@case \"$$PWD\" in */iso-*) sleep 1; i=0; while [ $$i -lt 200 ]; do "
        "echo 'warning: a line of another job that fills the tail of the output' >&2; i=$$((i+1)); done;; esac; true\n"
        ".PHONY: a b\n")))
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only",
               "--build-cmd", 'make -j2 CC="$CC"', "--test-cmd", "./app", "foo.c"])
    verdicts = {f["verdict"] for f in json.loads(res.stdout)["findings"]}
    assert "non-viable" not in verdicts and "error" in verdicts, (verdicts, res.stderr[-400:])
    # --markdown-summary with --out writes Markdown to the file
    root = project("md-out", lib)
    out = os.path.join(scratch, "md-out.md")
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--markdown-summary", "--out", out,
               "--build-cmd", "$CC main.c foo.c -o app", "--test-cmd", "./app", "foo.c"])
    body = open(out).read()
    assert body.lstrip().startswith("#") and "|" in body, body[:300]
    print("[cli] S26 archives behind -Wl and stripped or prebuilt ones, a signal under make -j, Markdown to --out.")



# --- D25: Codex review round 14 -------------------------------------------------------------------
def section_d25():
    linux = sys.platform.startswith("linux")
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}
    # __LINE__ after a comparison and a logical chain over several lines: the probe keeps the lines
    root = project("multiline-line", {
        "c.c": "int f(int a, int b, int c) {\n  int r = a && b &&\n         c;\n  return r * 1000 + __LINE__;\n}\n"
               "int g(int x) {\n  int r = x <\n          10;\n  return r * 1000 + __LINE__;\n}\n",
        "t.c": "int f(int, int, int);\nint g(int);\nint main(void) { return f(1, 1, 1) == 1004 && g(1) == 1009 ? 0 : 1; }\n"})
    for prof in ((), ("--full",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *prof,
                   "--build-cmd", "$CC c.c t.c -o app", "--test-cmd", "./app", "c.c"])
        rp = json.loads(res.stdout)
        assert rp["evaluation"] == "complete", (prof, rp["evaluation"], rp.get("error"))
        if prof:
            outer = [f for f in rp["findings"] if f["original"].startswith("a && b &&") and f["rule"] == "logical-op"]
            assert len(outer) == 1 and outer[0]["evidence"] != "source-replay", (prof, outer)
    # A build that adds its own object to a shipped archive: the archive is kept (its other members
    # come from nowhere else), and a plain build afterwards still links
    root = project("vendor-shim", {"glue.c": "int lt(int a, int b) { return a < b; }\n",
                                   "main.c": "int lt(int, int);\nint vend(void);\n"
                                             "int main(void) { return lt(1, 2) && !lt(2, 2) && vend() == 7 ? 0 : 1; }\n"})
    vsrc = os.path.join(scratch, "vend.c")
    with open(vsrc, "w") as f:
        f.write("int vend(void) { return 7; }\n")
    subprocess.run(f"cc -c {vsrc} -o vend.o && ar rcs libvendor.a vend.o && rm vend.o", shell=True, cwd=root, check=True)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", "$CC -c glue.c -o glue.o && ar rcs libvendor.a glue.o && $CC main.c -L. -lvendor -o app",
               "--test-cmd", "./app", "glue.c"])
    rp = json.loads(res.stdout)
    assert rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert os.path.exists(os.path.join(root, "libvendor.a")), os.listdir(root)
    assert "still instrumented" in res.stderr and "libvendor.a" in res.stderr, res.stderr[-600:]
    plain = subprocess.run("cc -c glue.c -o glue.o && ar rcs libvendor.a glue.o && cc main.c -L. -lvendor -o app && ./app",
                           shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr
    # -L and -l given to the linker: the archive's sites are judged and the archive removed
    links = ["-Wl,-Lbuild,-lfoo"]
    if linux:
        links += ["-Wl,-L,build,-lfoo", "-Lbuild -Xlinker -l -Xlinker foo"]
    for k, link in enumerate(links):
        root = project(f"linker-l-{k}", lib)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
                   "--build-cmd", f"mkdir -p build && $CC -c foo.c -o build/foo.o && ar rcs build/libfoo.a build/foo.o && "
                                  f"$CC -c main.c -o main.o && $CC -c bar.c -o bar.o && $CC main.o bar.o {link} -o app",
                   "--test-cmd", "./app", "foo.c", "bar.c"])
        rp = json.loads(res.stdout)
        files = {f["file"] for f in rp["findings"] if f["verdict"] == "killed"}
        assert "foo.c" in files and rp["evaluation"] == "complete", (link, files, rp["evaluation"], res.stderr[-400:])
        assert not os.path.exists(os.path.join(root, "build", "libfoo.a")), (link, os.listdir(os.path.join(root, "build")))
    # A symlink to the archive the build makes: an unchanged project resumes from its checkpoint
    root = project("archive-symlink", lib)
    ckpt = os.path.join(scratch, "archive-symlink.ckpt")
    args = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--checkpoint", ckpt,
            "--build-cmd", "$CC -c foo.c -o foo.o && ar rcs libfoo-impl.a foo.o && ln -sf libfoo-impl.a libfoo.a && "
                           "$CC main.c bar.c -L. -lfoo -o app", "--test-cmd", "./app", "foo.c"]
    for _ in range(2):
        res = run(args)
        assert res.returncode in (0, 2), (res.returncode, res.stderr[-400:])
    # A prebuilt thin archive (GNU ar T) whose member changes: a fingerprint mismatch
    if linux:
        root = project("thin-prebuilt", {"c.c": "int lt3(int a) { return a < 3; }\n",
                                         "t.c": "int lt3(int);\nint fixture_value(void);\n"
                                                "int main(void) { return lt3(fixture_value()) && !lt3(3) ? 0 : 1; }\n"})
        fix_src = os.path.join(scratch, "thin-fix.c")
        with open(fix_src, "w") as f:
            f.write("int fixture_value(void) { return 1; }\n")
        os.makedirs(os.path.join(root, "vendor"))
        subprocess.run(f"cc -c {fix_src} -o fix.o && ar crsT libfixture.a fix.o", shell=True, cwd=os.path.join(root, "vendor"), check=True)
        ckpt = os.path.join(scratch, "thin.ckpt")
        args = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--checkpoint", ckpt,
                "--build-cmd", "$CC c.c t.c -Lvendor -lfixture -o app", "--test-cmd", "./app", "c.c"]
        assert run(args).returncode in (0, 2)
        with open(fix_src, "w") as f:
            f.write("int fixture_value(void) { return 2; }\n")
        subprocess.run(f"cc -c {fix_src} -o fix.o", shell=True, cwd=os.path.join(root, "vendor"), check=True)
        res = run(args)
        assert res.returncode == 1 and "fingerprint mismatch" in res.stderr, (res.returncode, res.stderr[-400:])
    # A compiler stopped by a signal: in a shell chain (dash says nothing, the status is 143) and under
    # make 2>&1 (the message goes to stdout)
    stop = 'case "$$PWD" in */iso-*) kill -9 $$$$;; esac; '
    builds = {"chain": 'case "$PWD" in */iso-*) sh -c \'kill -TERM $$\';; esac && $CC main.c foo.c bar.c -o app',
              "make-stdout": 'make CC="$CC" 2>&1'}
    for name, build in builds.items():
        root = project(f"stopped-{name}", dict(lib, Makefile="app: main.c foo.c\n\t@" + stop + "$(CC) main.c foo.c bar.c -o app\n"))
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only",
                   "--build-cmd", build, "--test-cmd", "./app", "foo.c"])
        verdicts = {f["verdict"] for f in json.loads(res.stdout)["findings"]}
        assert "non-viable" not in verdicts and "error" in verdicts, (name, verdicts, res.stderr[-400:])
    # A signal during the baseline that the tests trap (exit 0): no saved verdict comes back
    root = project("ckpt-interrupted", lib)
    ckpt = os.path.join(scratch, "interrupted.ckpt")
    flag = os.path.join(scratch, "interrupted.flag")
    base = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--checkpoint", ckpt,
            "--build-cmd", "$CC main.c foo.c bar.c -o app"]
    # the same command in both runs (it is in the fingerprint); a file outside the project arms the trap
    arm = os.path.join(scratch, "interrupted.arm")
    # A single process handles TERM even between publishing readiness and sleeping.
    # No child needs to start or finish after the parent sees the flag.
    with open(os.path.join(root, "interrupt.py"), "w") as script:
        script.write("""import signal
import sys
import time

def trap(signum, frame):
    open(sys.argv[1] + ".trapped", "w").close()
    sys.exit(0)

signal.signal(signal.SIGTERM, trap)
open(sys.argv[1], "w").close()
time.sleep(20)
""")
    test = (f"./app && if [ -e {shlex.quote(arm)} ]; then rm {shlex.quote(arm)} && "
            f"exec {shlex.quote(sys.executable)} interrupt.py {shlex.quote(flag)}; fi")
    first = run(base + ["--test-cmd", test, "foo.c"])
    assert first.returncode in (0, 2) and json.loads(first.stdout)["summary"]["killed"] >= 1, first.stderr[-400:]
    open(arm, "w").close()
    proc = subprocess.Popen(base + ["--test-cmd", test, "foo.c"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + 120
    while not os.path.exists(flag) and time.time() < deadline and proc.poll() is None:
        time.sleep(0.1)
    assert os.path.exists(flag), "the baseline test did not start"
    proc.send_signal(signal.SIGTERM)
    out, err = proc.communicate(timeout=120)
    rp = json.loads(out)
    assert proc.returncode == 143 and not any(f["verdict"] in ("killed", "survived", "input-gap", "assertion-gap")
                                              for f in rp["findings"]), (proc.returncode, rp["summary"], err[-400:])
    assert os.path.exists(flag + ".trapped"), ("baseline missed TERM", err[-400:])
    assert rp["summary"]["unevaluated"] >= 1, (rp["summary"], err[-400:])
    assert all(not f.get("detail") for f in rp["findings"] if f["verdict"] == "unevaluated"), rp["findings"]
    print("[cli] S26 __LINE__ under the probe, shipped and linker-given archives, thin archives, stopped builds, an interrupted baseline.")



# --- D26: Codex review round 15 -------------------------------------------------------------------
def section_d26():
    linux = sys.platform.startswith("linux")
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    # -L given to the driver comes before -L given to the linker: the instrumented build/libfoo.a is
    # the one linked, not a plain vendor/libfoo.a
    root = project("l-order", lib)
    os.makedirs(os.path.join(root, "vendor"))
    subprocess.run("cc -c ../foo.c -o foo.o && ar rcs libfoo.a foo.o && rm foo.o", shell=True,
                   cwd=os.path.join(root, "vendor"), check=True)
    res, rp = analyze(root, "mkdir -p build && $CC -c foo.c -o build/foo.o && ar rcs build/libfoo.a build/foo.o && "
                            "$CC main.c bar.c -Wl,-Lvendor -Lbuild -lfoo -o app", "./app")
    killed = {f["file"] for f in rp["findings"] if f["verdict"] == "killed"}
    assert "foo.c" in killed and rp["evaluation"] == "complete", (killed, rp["evaluation"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "build", "libfoo.a")) and os.path.exists(os.path.join(root, "vendor", "libfoo.a"))
    # A universal archive (macOS) a build adds its own object to: judged, and kept
    if sys.platform == "darwin":
        root = project("universal", {"glue.c": "int lt(int a, int b) { return a < b; }\n",
                                     "main.c": "int lt(int, int);\nint vend(void);\n"
                                               "int main(void) { return lt(1, 2) && !lt(2, 2) && vend() == 7 ? 0 : 1; }\n"})
        vsrc = os.path.join(scratch, "uvend.c")
        with open(vsrc, "w") as f:
            f.write("int vend(void) { return 7; }\n")
        subprocess.run(f"/usr/bin/clang -arch arm64 -arch x86_64 -c {vsrc} -o vend.o && /usr/bin/libtool -static -o libvendor.a vend.o && rm vend.o",
                       shell=True, cwd=root, check=True)
        res, rp = analyze(root, "$CC -c glue.c -o glue.o && /usr/bin/libtool -static -o libvendor.a libvendor.a glue.o && "
                                "$CC main.c -L. -lvendor -o app", "./app", paths=("glue.c",))
        assert rp["summary"]["killed"] >= 1 and rp["evaluation"] == "complete", (rp["summary"], res.stderr[-400:])
        assert os.path.exists(os.path.join(root, "libvendor.a")), os.listdir(root)
    # The vendor member of a kept mixed archive is in the checkpoint: replacing it is a mismatch
    root = project("mixed-ckpt", {"glue.c": "int lt(int a, int b) { return a < b; }\n",
                                  "main.c": "int lt(int, int);\nint vend(void);\n"
                                            "int main(void) { return lt(1, 2) && !lt(2, 2) && vend() > 0 ? 0 : 1; }\n"})
    vsrc = os.path.join(scratch, "mvend.c")
    with open(vsrc, "w") as f:
        f.write("int vend(void) { return 7; }\n")
    subprocess.run(f"cc -c {vsrc} -o vend.o && ar rcs libvendor.a vend.o && rm vend.o", shell=True, cwd=root, check=True)
    ckpt = os.path.join(scratch, "mixed.ckpt")
    build = "$CC -c glue.c -o glue.o && ar rcs libvendor.a glue.o && $CC main.c -L. -lvendor -o app"
    for _ in range(2):
        res, _rp = analyze(root, build, "./app", "--checkpoint", ckpt, paths=("glue.c",))
        assert res.returncode in (0, 2), ("resumes", res.returncode, res.stderr[-400:])
    with open(vsrc, "w") as f:
        f.write("int vend(void) { return 8; }\n")
    subprocess.run(f"cc -c {vsrc} -o vend.o && ar rcs libvendor.a vend.o && rm vend.o", shell=True, cwd=root, check=True)
    res, _rp = analyze(root, build, "./app", "--checkpoint", ckpt, paths=("glue.c",))
    assert res.returncode == 1 and "fingerprint mismatch" in res.stderr, (res.returncode, res.stderr[-400:])
    # A link in the project to a thin archive outside it (GNU ar T) naming "fix.o": GNU ld reads it
    # beside the link, not beside the archive, and that object is the input
    if linux:
        ext = os.path.join(scratch, "thin-ext")
        os.makedirs(ext)
        with open(os.path.join(ext, "fix.c"), "w") as f:
            f.write("int fixture_value(void) { return 9; }\n")
        subprocess.run("cc -c fix.c -o fix.o && ar crsT libfixture.a fix.o", shell=True, cwd=ext, check=True)
        root = project("thin-link", {"c.c": "int lt3(int a) { return a < 3; }\n",
                                     "t.c": "int lt3(int);\nint fixture_value(void);\n"
                                            "int main(void) { return lt3(fixture_value()) && !lt3(3) ? 0 : 1; }\n"})
        vendor = os.path.join(root, "vendor")
        os.makedirs(vendor)
        os.symlink(os.path.join(ext, "libfixture.a"), os.path.join(vendor, "libfixture.a"))

        def fixture(v):
            with open(os.path.join(scratch, "thin-fix.c"), "w") as f:
                f.write(f"int fixture_value(void) {{ return {v}; }}\n")
            subprocess.run(f"cc -c {scratch}/thin-fix.c -o fix.o", shell=True, cwd=vendor, check=True)
        fixture(1)
        ckpt = os.path.join(scratch, "thin-link.ckpt")
        build = "$CC c.c t.c -Lvendor -lfixture -o app"
        res, _rp = analyze(root, build, "./app", "--checkpoint", ckpt, paths=("c.c",))
        assert res.returncode in (0, 2), res.stderr[-400:]
        fixture(2)
        res, _rp = analyze(root, build, "./app", "--checkpoint", ckpt, paths=("c.c",))
        assert res.returncode == 1 and "fingerprint mismatch" in res.stderr, (res.returncode, res.stderr[-400:])
    # A logical chain with a preprocessor branch inside: the baseline still builds and passes
    root = project("pp-chain", {"c.c": "int f(int a, int b, int c) {\n  return a && b &&\n#if FEATURE\n    c\n#else\n    !c\n#endif\n    ;\n}\n",
                                "t.c": "int f(int, int, int);\nint main(void) { return f(1, 1, 0) == 1 ? 0 : 1; }\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "./app", "--full", paths=("c.c",))
    assert rp and rp["evaluation"] == "complete", (rp and rp["evaluation"], res.stderr[-400:])
    # <iso646.h>: the outer || of "a or b || c" flipped is (a or b) && c in the source, as the probe
    root = project("iso646", {"c.c": "#include <iso646.h>\nint any3(int a, int b, int c) {\n  return a or b || c;\n}\n",
                              "t.c": "int any3(int, int, int);\nint main(void) { return any3(1, 0, 0) == 1 ? 0 : 1; }\n"})
    for prof in ("--full", "--source-only"):
        res, rp = analyze(root, "$CC c.c t.c -o app", "./app", prof, "--rule", "logical-op", paths=("c.c",))
        outer = [f for f in rp["findings"] if f["original"] == "a or b || c"]
        assert len(outer) == 1 and outer[0]["verdict"] == "killed", (prof, [(f["original"], f["replacement"], f["verdict"]) for f in rp["findings"]])
    # A fixture the source rebuild starts writes to its stdout later: it keeps running
    root = project("late-writer", lib)
    alive = os.path.join(scratch, "late-writer.alive")
    # each build's fixture is named after the build's directory; the tests check that one is alive
    key = "$(echo \"$PWD\" | cksum | cut -d' ' -f1)"
    res, rp = analyze(root, f"$CC main.c foo.c bar.c -o app && {{ (sleep 1; echo late || exit 1; touch {alive}.{key}) & }}",
                      f"sleep 3; test -f {alive}.{key}", "--source-only")
    assert rp and rp["evaluation"] == "complete" and rp["summary"]["survived"] >= 1 and \
        not any(f["verdict"] == "killed" for f in rp["findings"]), \
        ([(f["replacement"], f["verdict"], f.get("detail")) for f in rp["findings"]], res.stderr)
    # A compiler that crashes in a compound make recipe is no mutant that fails to compile
    root = project("make-segv", dict(lib, Makefile=(
        "app: main.c foo.c\n\t@case \"$$PWD\" in */iso-*) sh -c 'kill -SEGV $$$$';; esac && "
        "$(CC) main.c foo.c bar.c -o app.tmp && mv app.tmp app\n")))
    res, rp = analyze(root, 'make CC="$CC"', "./app", "--source-only")
    verdicts = {f["verdict"] for f in rp["findings"]}
    assert "non-viable" not in verdicts and "error" in verdicts, (verdicts, res.stderr[-400:])
    # A backslash in a line comment inside the expression: the rewrite goes through
    root = project("comment-backslash", {"c.c": "int both(int a, int b) {\n  return a // C:\\src\n         && b;\n}\n",
                                         "t.c": "int both(int, int);\nint main(void) { return both(1, 0) == 0 ? 0 : 1; }\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "./app", "--source-only", "--rule", "logical-op", paths=("c.c",))
    flip = [f for f in rp["findings"] if f["rule"] == "logical-op" and "||" in f["replacement"]]
    assert len(flip) == 1 and flip[0]["verdict"] == "killed", [(f["replacement"], f["verdict"], f.get("detail")) for f in rp["findings"]]
    # --audit with only margins it would skip (over several lines) needs no copy check, so a fixture
    # left out of the copy does not fail the run
    root = project("audit-skip", {"c.c": "int lt(int a, int n) {\n  return a <\n         n;\n}\n",
                                  "t.c": "int lt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n",
                                  "fixtures/data": "x\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "test -f fixtures/data && ./app", "--audit", "1",
                      "--rule", "comparison-margin", "--clone-exclude", "fixtures", paths=("c.c",))
    assert res.returncode in (0, 2) and rp["evaluation"] == "complete", (res.returncode, rp and rp["evaluation"], res.stderr[-400:])
    print("[cli] S26 -L order, universal and mixed archives, thin links, #if in a chain, iso646, late writers, crashed compilers, audit precheck.")



# --- D27: Codex review round 16 -------------------------------------------------------------------
def section_d27():
    linux = sys.platform.startswith("linux")
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    # A vendored LLVM bitcode archive is an input of the checkpoint (only the run's own bitcode is not)
    clang = shutil.which("clang") if linux else "/usr/bin/clang"
    if clang and os.path.exists(clang):
        root = project("lto-vendor", lib)
        os.makedirs(os.path.join(root, "vendor"))
        vsrc = os.path.join(scratch, "lto-vend.c")

        def vendor(v):
            with open(vsrc, "w") as f:
                f.write(f"int vend(void) {{ return {v}; }}\n")
            subprocess.run(f"{clang} -flto -c {vsrc} -o v.o && rm -f libvend.a && ar rcs libvend.a v.o && rm v.o",
                           shell=True, cwd=os.path.join(root, "vendor"), check=True)
        vendor(1)
        ckpt = os.path.join(scratch, "lto-vendor.ckpt")
        for _ in range(2):
            res, _rp = analyze(root, "$CC main.c foo.c bar.c -o app", "./app", "--checkpoint", ckpt)
            assert res.returncode in (0, 2), res.stderr[-400:]
        vendor(2)
        res, _rp = analyze(root, "$CC main.c foo.c bar.c -o app", "./app", "--checkpoint", ckpt)
        assert res.returncode == 1 and "fingerprint mismatch" in res.stderr, (res.returncode, res.stderr[-400:])
    # An archive of the build's own objects, one of them outside the targets: removed at the end, and
    # the next plain make makes it again and links
    root = project("archive-plain-member", dict(lib, Makefile=(
        "app: main.c libfoo.a\n\t$(CC) main.c -L. -lfoo -o app\n"
        "libfoo.a: foo.c bar.c\n\t$(CC) -c foo.c -o foo.o && $(CC) -c bar.c -o bar.o && ar rcs libfoo.a foo.o bar.o\n")))
    res, rp = analyze(root, 'make CC="$CC"', "./app")
    assert rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "libfoo.a")), os.listdir(root)
    plain = subprocess.run("make && ./app", shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr
    # An object-like macro holding ||: the flipped outer || reads (EITHER) && (c), as the probe
    root = project("macro-or", {"c.c": "#define EITHER a || b\nint f(int a, int b, int c) {\n  return EITHER || c;\n}\n",
                                "t.c": "int f(int, int, int);\nint main(void) { return f(1, 0, 0) == 1 ? 0 : 1; }\n"})
    for prof in ("--full", "--source-only"):
        res, rp = analyze(root, "$CC c.c t.c -o app", "./app", prof, "--rule", "logical-op", paths=("c.c",))
        outer = [f for f in rp["findings"] if f["original"] == "EITHER || c"]
        assert len(outer) == 1 and outer[0]["verdict"] == "killed", (prof, [(f["original"], f["replacement"], f["verdict"]) for f in rp["findings"]])
    # A comment before #if inside a chain: the baseline still builds and passes
    root = project("pp-comment", {"c.c": "int f(int a, int b) {\n  return a &&\n  /* feature */ #if FEATURE\n    b\n#else\n    !b\n#endif\n    ;\n}\n",
                                  "t.c": "int f(int, int);\nint main(void) { return f(1, 1) == 1 && f(1, 0) == 0 ? 0 : 1; }\n"})
    # the first branch active: the expression ends before #else
    res, rp = analyze(root, "$CC -DFEATURE=1 c.c t.c -o app", "./app", "--full", paths=("c.c",))
    assert rp and rp["evaluation"] == "complete", (rp and rp["evaluation"], res.stderr[-400:])
    # A backslash in a comment and a real line splice after it: the rewrite keeps the splice
    root = project("comment-splice", {"c.c": "int both(int a, int b) {\n  return a // Windows separator: \\ or /\n"
                                             "         && \\\n         b;\n}\n",
                                      "t.c": "int both(int, int);\nint main(void) { return both(1, 0) == 0 && both(1, 1) == 1 ? 0 : 1; }\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "./app", "--full", "--audit", "5", "--rule", "logical-op", paths=("c.c",))
    assert rp["evaluation"] == "complete" and rp["summary"]["source_replays"] >= 1 and \
        [f["verdict"] for f in rp["findings"]] == ["killed"], \
        ([(f["replacement"], f["verdict"], f.get("detail")) for f in rp["findings"]], rp["summary"])
    # Source rebuilds in parallel with TMPDIR inside the project, with private and shared TMPDIRs
    # (a timing race: this does not fail every time without the fix)
    for mode in ((), ("--shared-tmpdir",)):
        root = project("tmpdir-parallel" + ("-shared" if mode else ""), lib)
        os.makedirs(os.path.join(root, "tmp"))
        env = dict(os.environ, TMPDIR=os.path.join(root, "tmp"))
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only", "-j", "4", *mode,
                   "--build-cmd", "$CC main.c foo.c bar.c -o app", "--test-cmd", "./app", "foo.c", "bar.c"], env=env)
        rp = json.loads(res.stdout)
        assert rp["evaluation"] == "complete" and rp["summary"]["incomplete"] == 0 and rp["summary"]["source_replays"] >= 4, \
            (mode, rp["summary"], [(m["verdict"], m.get("detail")) for m in rp["findings"]], res.stderr)
    # A compiler aborting in a direct recipe: make says "Abort trap: 6" (macOS) or "Aborted"
    root = project("make-abort", dict(lib, Makefile=(
        "app: main.c foo.c\n\t@case \"$$PWD\" in */iso-*) kill -ABRT $$$$;; esac; $(CC) main.c foo.c bar.c -o app\n")))
    res, rp = analyze(root, 'make CC="$CC"', "./app", "--source-only")
    verdicts = {f["verdict"] for f in rp["findings"]}
    assert "non-viable" not in verdicts and "error" in verdicts, (verdicts, res.stderr[-400:])
    # GNU ld takes libfoo.a beside a libfoo.dylib (only ld64 reads that): an archive-only link judged
    if linux:
        root = project("dylib-beside", lib)
        res, rp = analyze(root, "$CC -c foo.c -o foo.o && ar rcs libfoo.a foo.o && touch libfoo.dylib && "
                                "$CC -c main.c -o main.o && $CC -c bar.c -o bar.o && ar rcs libmain.a main.o bar.o && "
                                "$CC -o app -L. -lmain -lfoo", "./app")
        killed = {f["file"] for f in rp["findings"] if f["verdict"] == "killed"}
        assert "foo.c" in killed, (killed, res.stderr[-400:])
    # A sanitizer re-run whose rewrite is refused (a __LINE__ it would move) is skipped, with the reason
    root = project("san-refused", {"c.c": "int f(int a) {\n  return (a &&\n          __LINE__ > 0);\n}\n",
                                   "t.c": "int f(int);\nint main(void) { f(1); return 0; }\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "./app", "--full", "--rule", "logical-operand",
                      "--sanitizer-build-cmd", "$CC c.c t.c -o app", "--sanitizer-scope", "all", paths=("c.c",))
    drop = [f for f in rp["findings"] if f["replacement"].startswith("(!!(__LINE__")]
    assert drop and all(f.get("sanitizer") == "skipped" and "rewritten" in f.get("sanitizer_skip_reason", "")
                        for f in drop) and rp["summary"]["sanitizer_inconclusive"] == 0, \
        ([(f["replacement"], f["verdict"], f.get("sanitizer"), f.get("sanitizer_skip_reason")) for f in rp["findings"]], rp["summary"])
    print("[cli] S26 vendored LTO, plain archive members, macro ||, comments before #if and backslashes, parallel TMPDIR, aborts, dylibs, refused rewrites.")



# --- D28: Codex review round 17 -------------------------------------------------------------------
def section_d28():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    # A work directory used again: an object an earlier run compiled is no object of this run, so a
    # vendor archive holding the same bytes is kept
    work = os.path.join(scratch, "reused-work")
    first = project("reused-a", {"glue.c": "int lt(int a, int b) { return a < b; }\n",
                                 "vend.c": "int vend(void) { return 7; }\n",
                                 "main.c": "int lt(int, int);\nint vend(void);\n"
                                           "int main(void) { return lt(1, 2) && !lt(2, 2) && vend() == 7 ? 0 : 1; }\n"})
    res, rp = analyze(first, "$CC -c vend.c -o vend.o && $CC main.c glue.c vend.o -o app", "./app", "--work-dir", work,
                      paths=("glue.c",))
    assert res.returncode in (0, 2), res.stderr[-400:]
    second = project("reused-b", {"glue.c": "int lt(int a, int b) { return a < b; }\n",
                                  "main.c": "int lt(int, int);\nint vend(void);\n"
                                            "int main(void) { return lt(1, 2) && !lt(2, 2) && vend() == 7 ? 0 : 1; }\n"})
    subprocess.run(f"ar rcs libvendor.a {first}/vend.o", shell=True, cwd=second, check=True)
    res, rp = analyze(second, "$CC -c glue.c -o glue.o && ar rcs libvendor.a glue.o && $CC main.c -L. -lvendor -o app",
                      "./app", "--work-dir", work, paths=("glue.c",))
    assert rp["summary"]["killed"] >= 1 and os.path.exists(os.path.join(second, "libvendor.a")), (rp["summary"], os.listdir(second))
    # An archive of C and assembly the build compiles: removed, and the next plain make links
    root = project("archive-asm", {"foo.c": lib["foo.c"], "main.c": lib["main.c"],
                                   "bar.S": "  .text\n  .globl " + ("_gt" if sys.platform == "darwin" else "gt") + "\n"
                                            + ("_gt" if sys.platform == "darwin" else "gt") + ":\n"
                                            + ("  cmp w0, w1\n  cset w0, gt\n  ret\n" if platform.machine() in ("arm64", "aarch64")
                                               else "  xorl %eax, %eax\n  cmpl %esi, %edi\n  setg %al\n  ret\n"),
                                   "Makefile": "app: main.c libfoo.a\n\t$(CC) main.c -L. -lfoo -o app\n"
                                               "libfoo.a: foo.c bar.S\n\t$(CC) -c foo.c -o foo.o && $(CC) -c bar.S -o bar.o && "
                                               "ar rcs libfoo.a foo.o bar.o\n"})
    res, rp = analyze(root, 'make CC="$CC"', "./app")
    assert rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "libfoo.a")), os.listdir(root)
    plain = subprocess.run("make && ./app", shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr
    # --audit on a source left out of the copies: its probe verdicts stand, nothing is rebuilt
    root = project("audit-excluded", lib)
    res, rp = analyze(root, "$CC main.c foo.c bar.c -o app", "./app", "--audit", "3", "--clone-exclude", "foo.c")
    assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1 and rp["summary"]["source_replays"] == 0 and \
        not any(f["verdict"] == "audit-disagreement" for f in rp["findings"]), \
        ([(f["replacement"], f["verdict"]) for f in rp["findings"]], rp["summary"], rp.get("error"), res.stderr[-600:])
    # GCC slim LTO objects in an archive: an unchanged project resumes from its checkpoint
    if sys.platform.startswith("linux") and cc_is_gcc():
        root = project("slim-lto", lib)
        ckpt = os.path.join(scratch, "slim-lto.ckpt")
        runs = []
        for _ in range(2):
            res, rp = analyze(root, "$CC -flto -fno-fat-lto-objects -c foo.c -o foo.o && gcc-ar rcs libfoo.a foo.o && "
                                    "$CC -flto main.c bar.c -L. -lfoo -o app", "./app", "--checkpoint", ckpt)
            assert res.returncode in (0, 2), res.stderr[-400:]
            runs.append(rp["summary"])
        assert runs[0]["killed"] >= 1 and runs[1]["killed"] == runs[0]["killed"] and runs[1]["probe_replays"] == 0, runs
    print("[cli] S26 reused work dirs, C and assembly archives, audit of an excluded source, slim LTO.")



def real_cc():
    """The compiler tmt-cc runs: TMT_REAL_CC, else /usr/bin/clang on macOS and cc elsewhere."""
    return os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if sys.platform == "darwin" else "cc")


def cc_is_gcc():
    """Whether the compiler tmt-cc runs is GCC; Ubuntu runs it as cc, whose banner does not say gcc."""
    out = subprocess.run(real_cc() + " -dM -E -x c /dev/null", shell=True, capture_output=True, text=True).stdout
    return "__GNUC__" in out and "__clang__" not in out


# --- D29: Codex review round 18 -------------------------------------------------------------------
def section_d29():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",), env=None):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths], env=env)
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    # A macro on the right of ||: a || EITHER is (a || b) || c, so the written || is not the inner
    # operator; no mutant may claim it is (a test that tells the two apart decides)
    root = project("macro-right", {"c.c": "#define EITHER b || c\nint f(int a, int b, int c) {\n  return a || EITHER;\n}\n",
                                   "t.c": "int f(int, int, int);\nint main(void) { return f(0, 0, 1) == 1 && f(1, 0, 0) == 1 ? 0 : 1; }\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "./app", "--full", "--rule", "logical-op", paths=("c.c",))
    wrong = [f for f in rp["findings"] if f["original"] == "a || EITHER"]
    assert not wrong, [(f["original"], f["replacement"], f["verdict"]) for f in rp["findings"]]
    # An archive found through LIBRARY_PATH: its mutants are judged and it is removed at the end
    root = project("library-path", lib)
    res, rp = analyze(root, "mkdir -p build && $CC -c foo.c -o build/foo.o && ar rcs build/libfoo.a build/foo.o && "
                            "LIBRARY_PATH=build $CC main.c bar.c -lfoo -o app", "./app")
    assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "build", "libfoo.a")), os.listdir(os.path.join(root, "build"))
    # An archive with a preprocessed source (.i) compiled through: removed, and the next plain make links
    root = project("archive-dot-i", {"foo.c": lib["foo.c"], "main.c": lib["main.c"], "bar.c": lib["bar.c"],
                                     "Makefile": "app: main.c libfoo.a\n\t$(CC) main.c -L. -lfoo -o app\n"
                                                 "libfoo.a: foo.c bar.c\n\t$(CC) -E bar.c -o gen.i && $(CC) -c foo.c -o foo.o && "
                                                 "$(CC) -c gen.i -o gen.o && ar rcs libfoo.a foo.o gen.o\n"})
    res, rp = analyze(root, 'make CC="$CC"', "./app")
    assert rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "libfoo.a")), os.listdir(root)
    plain = subprocess.run("make && ./app", shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr
    # A universal object packed by libtool (macOS): each slice is its own member
    if sys.platform == "darwin":
        root = project("universal-libtool", lib)
        res, rp = analyze(root, "$CC -arch arm64 -arch x86_64 -c foo.c -o foo.o && libtool -static -o libfoo.a foo.o && "
                                "$CC main.c bar.c -L. -lfoo -o app", "./app")
        assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-600:])
    # A plain archive member with a build stamp: an unchanged project resumes from its checkpoint
    root = project("stamp-member", dict(lib, **{"bar.c": lib["bar.c"] + "const char *bar_stamp = __TIME__;\n"}))
    ckpt = os.path.join(scratch, "stamp-member.ckpt")
    runs = []
    for k in range(2):
        if k:
            time.sleep(1.2)
        res, rp = analyze(root, "$CC -c bar.c -o bar.o && ar rcs libbar.a bar.o && $CC main.c foo.c -L. -lbar -o app",
                          "./app", "--checkpoint", ckpt)
        assert res.returncode in (0, 2), (k, res.returncode, res.stderr[-400:])
        runs.append(rp["summary"])
    assert runs[0]["killed"] >= 1 and runs[1]["killed"] == runs[0]["killed"] and runs[1]["probe_replays"] == 0, runs
    print("[cli] S26 macros right of ||, LIBRARY_PATH, .i compiles, universal objects, stamped members.")



# --- D30: Codex review round 19 -------------------------------------------------------------------
def section_d30():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    # A macro on the right of < with a conversion between the operators: a < CHECK is
    # (a < b) == expected; the baseline keeps its meaning and no mutant claims the written <
    root = project("macro-cast", {"c.c": "#define CHECK b == expected\nint f(int a, int b, long expected) {\n  return a < CHECK;\n}\n",
                                  "t.c": "int f(int, int, long);\nint main(void) { return f(2, 3, 1) == 1 && f(3, 2, 1) == 0 ? 0 : 1; }\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "./app", "--full", paths=("c.c",))
    assert res.returncode in (0, 2) and rp is not None, res.stderr[-400:]
    assert not [f for f in rp["findings"] if f["original"] == "a < CHECK"], \
        [(f["original"], f["replacement"], f["verdict"]) for f in rp["findings"]]
    # LIBRARY_PATH comes before the -L directories given to the linker: build/libfoo.a is the one linked
    root = project("library-path-order", lib)
    os.makedirs(os.path.join(root, "vendor"))
    vend_src = os.path.join(scratch, "vend-lt.c")
    with open(vend_src, "w") as f:
        f.write("int lt(int a, int b) { return a < b; }\n")
    subprocess.run(f"cc -c {vend_src} -o vend.o && ar rcs libfoo.a vend.o && rm vend.o", shell=True,
                   cwd=os.path.join(root, "vendor"), check=True)
    res, rp = analyze(root, "mkdir -p build && $CC -c foo.c -o build/foo.o && ar rcs build/libfoo.a build/foo.o && "
                            "LIBRARY_PATH=build $CC main.c bar.c -Wl,-L,vendor -lfoo -o app", "./app")
    assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert os.path.exists(os.path.join(root, "vendor", "libfoo.a")) and \
        not os.path.exists(os.path.join(root, "build", "libfoo.a")), (os.listdir(root), os.listdir(os.path.join(root, "build")))
    # A universal compile and link in one command (macOS)
    if sys.platform == "darwin":
        root = project("universal-direct", lib)
        res, rp = analyze(root, "$CC -arch arm64 -arch x86_64 main.c foo.c bar.c -o app", "./app")
        assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-600:])
    # -xc joined, without -o, and a batch of 17 plain sources: removed, and the next plain make links
    extra = {f"p{i}.c": f"int p{i}(void) {{ return {i}; }}\n" for i in range(17)}
    plist = " ".join(f"p{i}.c" for i in range(17))
    olist = " ".join(f"p{i}.o" for i in range(17))
    # (gen.src: make has no rule to remake it from gen.o)
    root = project("plain-batch", dict(lib, **{"gen.src": lib["bar.c"]}, **extra, **{
        "Makefile": "app: main.c libfoo.a\n\t$(CC) main.c -L. -lfoo -o app\n"
                    f"libfoo.a: foo.c gen.src {plist}\n\t$(CC) -c foo.c -o foo.o && $(CC) -xc -c gen.src && $(CC) -c {plist} && "
                    f"ar rcs libfoo.a foo.o gen.o {olist}\n"}))
    res, rp = analyze(root, 'make CC="$CC"', "./app")
    assert rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert not os.path.exists(os.path.join(root, "libfoo.a")), os.listdir(root)
    plain = subprocess.run("make && ./app", shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr
    # A stamped object compiled plain with -flto (LLVM bitcode) beside the link: the checkpoint resumes
    if subprocess.run(real_cc() + " -flto -c -x c /dev/null -o /dev/null", shell=True, capture_output=True).returncode == 0 \
            and not cc_is_gcc():
        root = project("stamp-lto", dict(lib, **{"bar.c": lib["bar.c"] + "const char *bar_stamp = __TIME__;\n"}))
        ckpt = os.path.join(scratch, "stamp-lto.ckpt")
        runs = []
        for k in range(2):
            if k:
                time.sleep(1.2)
            res, rp = analyze(root, "$CC -flto -c bar.c -o bar.o && $CC -flto main.c foo.c bar.o -o app", "./app",
                              "--checkpoint", ckpt)
            assert res.returncode in (0, 2), (k, res.returncode, res.stderr[-400:])
            runs.append(rp["summary"])
        assert runs[0]["killed"] >= 1 and runs[1]["killed"] == runs[0]["killed"] and runs[1]["probe_replays"] == 0, runs
    print("[cli] S26 macros through casts, LIBRARY_PATH order, universal links, -xc and batches, stamped LTO objects.")



# --- D31: Codex review round 20 -------------------------------------------------------------------
def section_d31():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",), fmt="json"):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", fmt, *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        if fmt != "json":
            return res, res.stdout
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    # One -c of a target and other sources (C, assembly): every object where the compiler puts it
    for name, build in (("batch-c", "$CC -c foo.c bar.c && $CC main.c foo.o bar.o -o app"),
                        ("batch-asm", "$CC -c foo.c z.S && $CC -c bar.c && $CC main.c foo.o bar.o z.o -o app")):
        root = project(name, dict(lib, **{"z.S": "  .text\n"}))
        res, rp = analyze(root, build, "./app")
        assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
            (name, rp and rp["summary"], res.stderr[-400:])
    # An empty LIBRARY_PATH entry is the working directory, searched before vendor
    root = project("library-path-empty", lib)
    os.makedirs(os.path.join(root, "vendor"))
    vend_src = os.path.join(scratch, "vend-lt2.c")
    with open(vend_src, "w") as f:
        f.write("int lt(int a, int b) { return a < b; }\n")
    subprocess.run(f"cc -c {vend_src} -o vend.o && ar rcs libfoo.a vend.o && rm vend.o", shell=True,
                   cwd=os.path.join(root, "vendor"), check=True)
    res, rp = analyze(root, "$CC -c foo.c -o foo.o && ar rcs libfoo.a foo.o && LIBRARY_PATH=:vendor $CC main.c bar.c -lfoo -o app",
                      "./app")
    assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    assert os.path.exists(os.path.join(root, "vendor", "libfoo.a")) and not os.path.exists(os.path.join(root, "libfoo.a")), \
        os.listdir(root)
    # GNU ?: with and without a macro: the baseline keeps its meaning, one site per comparison
    root = project("elvis", {"c.c": "#define FALLBACK b ?: c\nint f(int a, int b, int c) {\n  return a || FALLBACK;\n}\n"
                                    "int g(int a, int b, int c) { return (a < b) ?: c; }\n",
                             "t.c": "int f(int, int, int);\nint g(int, int, int);\n"
                                    "int main(void) { return f(0, 0, 7) == 7 && g(1, 2, 9) == 1 && g(2, 1, 9) == 9 ? 0 : 1; }\n"})
    res, rp = analyze(root, "$CC c.c t.c -o app", "./app", "--full", paths=("c.c",))
    assert res.returncode in (0, 2) and rp is not None, res.stderr[-400:]
    # (and g's return value: f's holds the macro)
    assert {(f["fn"], f["rule"]) for f in rp["findings"]} >= {("g", "comparison-boundary"), ("g", "return-value")}, \
        [(f["fn"], f["rule"], f["original"]) for f in rp["findings"]]
    assert rp["summary"]["sites"] == 2 and not [f for f in rp["findings"] if f["original"] == "a || FALLBACK"] and \
        rp["summary"]["unreached"] == 0, (rp["summary"], [(f["original"], f["verdict"]) for f in rp["findings"]])
    # An incremental make that reuses an object outside the targets: the checkpoint resumes
    root = project("incremental-archive", dict(lib, **{
        "Makefile": "app: main.c libfoo.a\n\t$(CC) main.c -L. -lfoo -o app\n"
                    "libfoo.a: foo.o bar.o\n\trm -f libfoo.a && ar rcs libfoo.a foo.o bar.o\n"
                    "foo.o: foo.c\n\t$(CC) -c foo.c -o foo.o\nbar.o: bar.c\n\t$(CC) -c bar.c -o bar.o\n"}))
    ckpt = os.path.join(scratch, "incremental-archive.ckpt")
    runs = []
    for _ in range(2):
        res, rp = analyze(root, 'make CC="$CC"', "./app", "--checkpoint", ckpt)
        assert res.returncode in (0, 2), (res.returncode, res.stderr[-400:])
        runs.append(rp["summary"])
    assert os.path.exists(os.path.join(root, "bar.o")), os.listdir(root)
    assert runs[0]["killed"] >= 1 and runs[1]["killed"] == runs[0]["killed"] and runs[1]["probe_replays"] == 0, runs
    # -static-pie takes the archive beside a shared library (Linux, where static-pie links)
    if sys.platform.startswith("linux") and subprocess.run(
            "printf 'int main(void){return 0;}' | cc -static-pie -x c - -o /dev/null", shell=True,
            capture_output=True).returncode == 0:
        root = project("static-pie", lib)
        subprocess.run(f"cc -shared -fPIC {vend_src} -o libfoo.so", shell=True, cwd=root, check=True)
        res, rp = analyze(root, "$CC -fPIE -c foo.c -o foo.o && ar rcs libfoo.a foo.o && "
                                "$CC -static-pie main.c bar.c -L. -lfoo -o app", "./app")
        assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    # A survivor whose text holds a backtick: the Markdown code span keeps it whole
    root = project("md-backtick", {"c.c": "int tick(char c) { return c == '`'; }\n",
                                   "t.c": "int tick(char);\nint main(void) { (void)tick('a'); return 0; }\n"})
    res, md = analyze(root, "$CC c.c t.c -o app", "./app", "--full", paths=("c.c",), fmt="markdown")
    assert "``c == '`'``" in md, md[-1200:]
    print("[cli] S26 mixed -c batches, empty LIBRARY_PATH entries, GNU ?:, incremental archives, static-pie, backticks.")



# --- D32: Codex review round 21 -------------------------------------------------------------------
def section_d32():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",), fmt="json"):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", fmt, *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        if fmt != "json":
            return res, res.stdout
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    # A -c batch with -MMD -MP: the target's object is removed, the other keeps its dependency file,
    # and the next plain make links and follows a header of the other
    root = project("batch-deps", dict(lib, **{
        "h.h": "#define GT_SIGN 1\n",
        "bar.c": "#include \"h.h\"\nint gt(int a, int b) { return GT_SIGN ? a > b : a < b; }\n",
        "Makefile": "app: main.c foo.o bar.o\n\t$(CC) main.c foo.o bar.o -o app\n"
                    "foo.o bar.o: foo.c bar.c\n\t$(CC) -c -MMD -MP foo.c bar.c\n-include foo.d bar.d\n"}))
    res, rp = analyze(root, 'make CC="$CC"', "./app")
    assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    names = os.listdir(root)
    assert "foo.o" not in names and "bar.o" in names and "bar.d" in names, names
    with open(os.path.join(root, "bar.d")) as f:
        assert "h.h" in f.read()
    plain = subprocess.run("make && ./app", shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr
    time.sleep(1.1)
    with open(os.path.join(root, "h.h"), "w") as f:
        f.write("#define GT_SIGN 0\n")
    again = subprocess.run("make", shell=True, cwd=root, capture_output=True, text=True)
    assert "bar.c" in again.stdout, again.stdout
    # A -c batch after the link of a.out: the link's mutants stay
    root = project("aout-then-batch", lib)
    res, rp = analyze(root, "$CC main.c foo.c bar.c && $CC -c bar.c main.c", "./a.out")
    assert rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp["summary"], res.stderr[-400:])
    # -x for each input: the target is compiled as C
    root = project("per-input-x", dict(lib, **{"z.S": "  .text\n"}))
    res, rp = analyze(root, "$CC -c -x c foo.c -x assembler-with-cpp z.S && $CC main.c foo.o bar.c z.o -o app", "./app")
    assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, (rp and rp["summary"], res.stderr[-400:])
    # A universal archive whose plain object an incremental build reuses: the checkpoint resumes (macOS)
    if sys.platform == "darwin":
        root = project("universal-incremental", dict(lib, **{
            "Makefile": "U = -arch arm64 -arch x86_64\n"
                        "app: main.c libfoo.a\n\t$(CC) main.c -L. -lfoo -o app\n"
                        "libfoo.a: foo.o bar.o\n\trm -f libfoo.a && libtool -static -o libfoo.a foo.o bar.o\n"
                        "foo.o: foo.c\n\t$(CC) $(U) -c foo.c -o foo.o\nbar.o: bar.c\n\t$(CC) $(U) -c bar.c -o bar.o\n"}))
        ckpt = os.path.join(scratch, "universal-incremental.ckpt")
        runs = []
        for _ in range(2):
            res, rp = analyze(root, 'make CC="$CC"', "./app", "--checkpoint", ckpt)
            assert res.returncode in (0, 2), (res.returncode, res.stderr[-400:])
            runs.append(rp["summary"])
        assert runs[0]["killed"] >= 1 and runs[1]["killed"] == runs[0]["killed"] and runs[1]["probe_replays"] == 0, runs
    # Nine backticks in a row: the code span's fence is longer
    root = project("md-backticks", {"c.c": "int tick(const char *s) { return s[0] == \"`````````\"[0]; }\n",
                                    "t.c": "int tick(const char *);\nint main(void) { (void)tick(\"a\"); return 0; }\n"})
    res, md = analyze(root, "$CC c.c t.c -o app", "./app", "--full", paths=("c.c",), fmt="markdown")
    assert "`" * 10 + 's[0] == "' + "`" * 9 + '"[0]' + "`" * 10 in md, md[-1200:]
    print("[cli] S26 -c batches with dependency files, a.out manifests, -x per input, universal incremental, long fences.")



# --- D33: Codex review round 22 -------------------------------------------------------------------
def section_d33():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    def ok(name, rp, res):
        assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
            (name, rp and rp.get("error"), rp and rp["summary"], res.stderr[-400:])

    # -x c with an option that takes a value, and -x none before the next source
    root = project("x-with-values", dict(lib, **{"vendor/include/v.h": "\n"}))
    res, rp = analyze(root, "mkdir -p build && $CC -x c -isystem vendor/include -c foo.c -o build/foo.o && "
                            "$CC main.c bar.c build/foo.o -o app", "./app")
    ok("x-isystem", rp, res)
    root = project("x-none-link", lib)
    res, rp = analyze(root, "$CC -x c foo.c -x none main.c bar.c -o app", "./app")
    ok("x-none", rp, res)
    # Dependency files of a split -c: Make-escaped paths, -MP for the split source, -MD keeps system
    # headers, no runtime header, and a work directory with a space
    root = project("deps-escaped", dict(lib, **{"src dir/foo.c": "#include \"fh.h\"\n#include <s.h>\nint lt(int a, int b) { return a < b; }\n",
                                                 "src dir/fh.h": "\n", "sys/s.h": "\n"}))
    os.remove(os.path.join(root, "foo.c"))
    res, rp = analyze(root, "$CC -c -MD -MP -isystem sys 'src dir/foo.c' bar.c && $CC main.c foo.o bar.o -o app", "./app",
                      "--work-dir", os.path.join(scratch, "work dir"), paths=("src dir/foo.c",))
    ok("deps", rp, res)
    with open(os.path.join(root, "foo.d")) as f:
        dep = f.read()
    assert "src\\ dir/foo.c" in dep and "fh.h:" in dep and "s.h" in dep and "tmt_c_rt.h" not in dep and "tu_" not in dep, dep
    # A launcher that links and then fails: the instrumented program is removed all the same
    root = project("launcher-fails", dict(lib, **{"launch.sh": "#!/bin/sh\n" + real_cc() + " \"$@\" || exit $?\n"
                                                               "case \" $* \" in *\" -o app \"*) exit 1 ;; esac\n"}))
    os.chmod(os.path.join(root, "launch.sh"), 0o755)
    res, rp = analyze(root, "TMT_REAL_CC=$PWD/launch.sh $CC main.c foo.c bar.c -o app || true", "./app")
    assert res.returncode == 3 and not os.path.exists(os.path.join(root, "app")), (res.returncode, os.listdir(root))
    # A loose object reached through a link from outside the project, after its archive by name
    out = os.path.join(scratch, "linked-out")
    os.makedirs(out)
    root = project("symlinked-object", lib)
    os.symlink(os.path.join(out, "z.o"), os.path.join(root, "z.o"))
    ckpt = os.path.join(scratch, "symlinked-object.ckpt")
    runs = []
    for _ in range(2):
        res, rp = analyze(root, f"$CC -c foo.c -o foo.o && ( test -f {out}/z.o || $CC -c bar.c -o {out}/z.o ) && "
                                "rm -f libfoo.a && ar rcs libfoo.a foo.o z.o && $CC main.c -L. -lfoo -o app",
                          "./app", "--checkpoint", ckpt)
        assert res.returncode in (0, 2), (res.returncode, res.stderr[-400:])
        runs.append(rp["summary"])
    assert runs[0]["killed"] >= 1 and runs[1]["killed"] == runs[0]["killed"] and runs[1]["probe_replays"] == 0, runs
    # An archive named in a linker response file, and objects in one
    root = project("linker-rsp", lib)
    res, rp = analyze(root, "$CC -c foo.c -o foo.o && ar rcs libfoo.a foo.o && echo libfoo.a > libs.rsp && "
                            "$CC main.c bar.c -Wl,@libs.rsp -o app", "./app")
    ok("rsp-archive", rp, res)
    assert not os.path.exists(os.path.join(root, "libfoo.a")), os.listdir(root)
    root = project("linker-rsp-objects", lib)
    res, rp = analyze(root, "$CC -c foo.c main.c bar.c && echo main.o foo.o bar.o > all.rsp && $CC -Wl,@all.rsp -o app",
                      "./app")
    ok("rsp-objects", rp, res)
    # -c -emit-llvm of a target and another source: each writes its .bc
    if not cc_is_gcc():
        root = project("emit-llvm", lib)
        res, rp = analyze(root, "$CC -c -emit-llvm foo.c bar.c && test -f foo.bc && test -f bar.bc && "
                                "$CC main.c foo.c bar.c -o app", "./app")
        ok("emit-llvm", rp, res)
    print("[cli] S26 -x with values and none, escaped dependency files, failing launchers, linked objects, response files, -emit-llvm.")



# --- D34: Codex review round 23 -------------------------------------------------------------------
def section_d34():
    lib = {"foo.c": "int lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    def ok(name, rp, res):
        assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
            (name, rp and rp.get("error"), rp and rp["summary"], res.stderr[-400:])

    # -x c in effect to the end of a link, and --output with -x c
    root = project("x-trailing", lib)
    res, rp = analyze(root, "$CC -x c main.c foo.c bar.c -o app", "./app")
    ok("x-trailing", rp, res)
    root = project("x-long-output", lib)
    res, rp = analyze(root, "mkdir -p build && $CC -x c -c --output build/foo.o foo.c && $CC main.c bar.c build/foo.o -o app",
                      "./app")
    ok("x-long-output", rp, res)
    # LLVM bitcode compiled alone and in a batch, then linked as .bc
    if not cc_is_gcc():
        for name, build in (("bc-single", "$CC -c -emit-llvm foo.c && test -f foo.bc && $CC -c -emit-llvm bar.c -o bar.bc && "
                                          "$CC main.c foo.bc bar.bc -o app"),
                            ("bc-batch", "$CC -c -emit-llvm foo.c bar.c && $CC main.c foo.bc bar.bc -o app")):
            root = project(name, lib)
            res, rp = analyze(root, build, "./app")
            ok(name, rp, res)
    # Dependency files under joined -MF, an object named .obj, and -MD then -MMD; a Makefile reads them
    root = project("deps-spellings", dict(lib, **{
        "foo.c": "#include <s.h>\nint lt(int a, int b) { return a < b; }\n", "sys/s.h": "\n",
        "Makefile": "app: main.c bar.c build/foo.o\n\t$(CC) main.c bar.c build/foo.o -o app\n"
                    "build/foo.o: foo.c\n\tmkdir -p build deps && $(CC) -isystem sys -MD -MMD -MFdeps/foo.d -c foo.c -o build/foo.o\n"
                    "-include deps/foo.d\n"}))
    res, rp = analyze(root, 'make CC="$CC" && $CC -isystem sys -MMD -c foo.c -o build/x.obj', "./app")
    ok("deps-spellings", rp, res)
    for dep in ("deps/foo.d", "build/x.d"):
        with open(os.path.join(root, dep)) as f:
            text = f.read()
        assert "foo.c" in text and "tu_" not in text and "s.h" not in text, (dep, text)
    plain = subprocess.run("make && ./app", shell=True, cwd=root, capture_output=True, text=True)
    assert plain.returncode == 0, plain.stdout + plain.stderr
    # The output named in a linker response file: judged, and removed at the end
    root = project("rsp-output", lib)
    res, rp = analyze(root, "$CC -c main.c foo.c bar.c && echo '-o app main.o foo.o bar.o' > link.rsp && $CC -Wl,@link.rsp",
                      "./app")
    ok("rsp-output", rp, res)
    assert not os.path.exists(os.path.join(root, "app")), os.listdir(root)
    print("[cli] S26 trailing -x, --output, bitcode links, dependency spellings, outputs in response files.")



# --- D35: Codex review round 24 -------------------------------------------------------------------
def section_d35():
    lib = {"foo.c": "#include <s.h>\nint lt(int a, int b) { return a < b; }\n",
           "bar.c": "int gt(int a, int b) { return a > b; }\n", "sys/s.h": "\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) ? 0 : 1; }\n"}

    def analyze(root, build, test, *extra, paths=("foo.c",)):
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", *extra,
                   "--build-cmd", build, "--test-cmd", test, *paths])
        return res, json.loads(res.stdout) if res.stdout.strip() else None

    def ok(name, rp, res):
        assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
            (name, rp and rp.get("error"), rp and rp["summary"], res.stderr[-400:])

    def depfiles(root):
        found = {}
        for dirpath, _dirs, names in os.walk(root):
            for nm in names:
                if nm.endswith(".d"):
                    path = os.path.join(dirpath, nm)
                    with open(path) as f:
                        found[os.path.relpath(path, root)] = "s.h" in f.read()
        return found

    def same_depfiles(name, build):
        plain_root = project(name + "-plain", lib)
        subprocess.run(build.replace("$CC", real_cc()), shell=True, cwd=plain_root, check=True, capture_output=True)
        root = project(name, lib)
        res, rp = analyze(root, build, "./app")
        ok(name, rp, res)
        assert depfiles(root) == depfiles(plain_root), (name, depfiles(root), depfiles(plain_root))

    # A joined -MF, and -MF/dev/null: the device is left a device, the file names the source
    root = project("dep-symlink", lib)
    os.makedirs(os.path.join(root, "deps"))
    res, rp = analyze(root, "$CC -isystem sys -MMD -MFdeps/foo.d -c foo.c -o foo.o && $CC -isystem sys -MMD -MF/dev/null -c bar.c -o bar.o && "
                            "$CC main.c foo.o bar.o -o app", "./app")
    ok("dep-symlink", rp, res)
    assert stat.S_ISCHR(os.stat("/dev/null").st_mode)
    with open(os.path.join(root, "deps", "foo.d")) as f:
        text = f.read()
    assert "foo.c" in text and "tu_" not in text, text
    # A driver may follow the symlink or replace it. Match the plain compiler either way.
    same_depfiles("dep-follow", "touch regular.d && ln -s regular.d link.d && "
                  "$CC -isystem sys -MMD -MF link.d -c foo.c -o foo.o && $CC main.c bar.c foo.o -o app")
    def link_state(case):
        path = os.path.join(scratch, case, "link.d")
        return os.readlink(path) if os.path.islink(path) else None
    assert link_state("dep-follow") == link_state("dep-follow-plain")
    # Objects named .obj, and bitcode in a linker response file
    root = project("obj-link", lib)
    res, rp = analyze(root, "$CC -isystem sys -c foo.c -o foo.obj && $CC main.c bar.c foo.obj -o app", "./app")
    ok("obj-link", rp, res)
    assert not os.path.exists(os.path.join(root, "app")), os.listdir(root)
    if not cc_is_gcc():
        # A compiler that can emit bitcode may use a linker that cannot read it.
        probe = project("bc-rsp-plain", lib)
        subprocess.run([real_cc(), "-isystem", "sys", "-c", "-emit-llvm", "foo.c", "-o", "foo.bc"],
                       cwd=probe, check=True)
        with open(os.path.join(probe, "objs.rsp"), "w") as f:
            f.write("foo.bc\n")
        link = run([real_cc(), "main.c", "bar.c", "-Wl,@objs.rsp", "-o", "app"], cwd=probe)
        if link.returncode == 0:
            root = project("bc-rsp", lib)
            res, rp = analyze(root, "$CC -isystem sys -c -emit-llvm foo.c -o foo.bc && echo foo.bc > objs.rsp && "
                                    "$CC main.c bar.c -Wl,@objs.rsp -o app", "./app")
            ok("bc-rsp", rp, res)
        else:
            print("[cli] bc-rsp skipped, plain bitcode link failed:", link.stderr[:300])
    # Dependency files as the plain build writes them: a link that compiles a source outside the
    # targets, a shared library output, and -MD with -MMD in a -c batch
    same_depfiles("dep-link-other", "$CC -isystem sys -c foo.c -o foo.o && $CC -MMD main.c bar.c foo.o -o app")
    same_depfiles("dep-so", "mkdir -p build && $CC -isystem sys -MMD -shared -fPIC foo.c -o build/libfoo.so && "
                            "$CC -isystem sys main.c bar.c foo.c -o app")
    same_depfiles("dep-md-mmd", "$CC -c -MD -MMD -isystem sys foo.c bar.c && $CC main.c foo.o bar.o -o app")
    # More than 4096 linker arguments in a response file, the objects and output after them
    root = project("big-rsp", lib)
    with open(os.path.join(root, "link.rsp"), "w") as f:
        f.write("-L.\n" * 5000 + "main.o foo.o bar.o -o app\n")
    res, rp = analyze(root, "$CC -isystem sys -c main.c foo.c bar.c && $CC -Wl,@link.rsp", "./app")
    ok("big-rsp", rp, res)
    assert not os.path.exists(os.path.join(root, "app")), os.listdir(root)
    # The limit applies after expanding the response file, including the driver's own flags.
    root = project("link-cap", {})
    env = dict(os.environ, TMT_WORK_DIR=root, TMT_PROJECT_ROOT=root, TMT_RUNTIME_DIR=root,
               TMT_REAL_CC="/usr/bin/true")
    for count, flag in ((262145, "-###"), (262144, "-L."), (262145, "-L.")):
        with open(os.path.join(root, "limit.rsp"), "w") as f:
            f.write("-L.\n" * (count - 1))
        res = run([os.path.join(os.path.dirname(tmtc), "tmt-cc"), flag, "-Wl,@limit.rsp"], cwd=root, env=env)
        assert res.returncode == 0, res.stderr
        overflow = count > 262144 and flag != "-###"
        assert ("more than 262144 linker arguments" in res.stderr) == overflow, res.stderr
        assert os.path.isfile(os.path.join(root, "link-args-limit")) == overflow, count
    print("[cli] S26 linked and device dependency files, .obj and bitcode links, plain-matching dependency files, big response files.")



# --- D36: Codex review round 25 -------------------------------------------------------------------
def section_d36():
    lib = {"foo.c": "#include <s.h>\nint lt(int a, int b) { return a < b; }\n",
           "bar.c": "#include <t.h>\nint gt(int a, int b) { return a > b; }\n",
           "helper.c": "#include <t.h>\nint three(void) { return 3; }\n",
           "sys/s.h": "\n", "sys/t.h": "\n",
           "main.c": "int lt(int, int);\nint gt(int, int);\nint three(void);\n"
                     "int main(void) { return lt(1, 2) && !lt(2, 2) && gt(2, 1) && three() == 3 ? 0 : 1; }\n"}

    def rules(text):
        """A dependency file as {target: prerequisites}, layout and order aside"""
        out = {}
        for line in text.replace("\\\n", " ").splitlines():
            if ":" not in line or not line.strip():
                continue
            target, _, prereqs = line.partition(": ")
            out.setdefault(target.strip(), set()).update(prereqs.split())
        return out

    def dep_rules(root, stdout_dep=None):
        found = {}
        for dirpath, _dirs, names in os.walk(root):
            for nm in names:
                if nm.endswith(".d"):
                    path = os.path.join(dirpath, nm)
                    with open(path) as f:
                        found[os.path.relpath(path, root)] = rules(f.read())
        return found

    def same_as_plain(name, build, test="./app", paths=("foo.c",)):
        plain_root = project(name + "-plain", lib)
        subprocess.run(build.replace("$CC", real_cc()), shell=True, cwd=plain_root, check=True, capture_output=True)
        root = project(name, lib)
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
                   "--build-cmd", build, "--test-cmd", test, *paths])
        rp = json.loads(res.stdout) if res.stdout.strip() else None
        assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
            (name, rp and rp.get("error"), rp and rp["summary"], res.stderr[-600:])
        got, want = dep_rules(root), dep_rules(plain_root)
        assert got == want, (name, got, want)

    # Links that compile sources: a target without sites, a target compiled first or last
    same_as_plain("link-sitefree", "$CC -isystem sys -MMD main.c bar.c foo.c helper.c -o app", paths=("foo.c", "helper.c"))
    same_as_plain("link-target-last", "$CC -isystem sys -MMD -MF app.d main.c bar.c helper.c foo.c -o app")
    same_as_plain("link-target-first", "$CC -isystem sys -MMD -MF app.d foo.c main.c bar.c helper.c -o app")
    # The output the driver names, not the one the linker is given
    same_as_plain("link-driver-out", "$CC -isystem sys -MMD main.c bar.c helper.c foo.c -o driver.out -Wl,-o,app", "./app")
    # Targets named with -MT (several) and -MQ
    same_as_plain("dep-targets", "$CC -isystem sys -c -MMD -MT 'a b' -MT foo.o -MQ 'build/my app' foo.c bar.c helper.c && "
                                 "$CC main.c foo.o bar.o helper.o -o app")
    # Dependencies written to standard output
    same_as_plain("dep-stdout", "$CC -isystem sys -MMD -MF - -c foo.c -o foo.o > foo.d && "
                                "$CC -isystem sys -c bar.c helper.c && $CC main.c foo.o bar.o helper.o -o app")
    # -MMD and -MD in both orders on a split compile
    same_as_plain("dep-mmd-md", "$CC -c -MMD -MD -isystem sys foo.c bar.c helper.c && $CC main.c foo.o bar.o helper.o -o app")
    same_as_plain("dep-md-mmd2", "$CC -c -MD -MMD -isystem sys foo.c bar.c helper.c && $CC main.c foo.o bar.o helper.o -o app")
    for i, row in enumerate(rows("link_dep.tsv")):
        flags = "-MMD" if row["Flags"] == "user" else "-MD -MMD"
        output = {"implicit": "", "app": "-o app", "shared_name": "-o app.x"}[row["Output"]]
        test = {"implicit": "./a.out", "app": "./app", "shared_name": "./app.x"}[row["Output"]]
        sources = "main.c bar.c helper.c"
        sources = "foo.c " + sources if row["Position"] == "first" else sources + " foo.c"
        same_as_plain(f"link-dep-{i}", f"$CC -isystem sys {flags} {sources} {output}", test)
    # An archive member the link leaves out is not expected to run
    root = project("ar-unused", {"used.c": "int used(void) { return 1; }\n",
                                 "unused.c": "int unused_lt(int a, int b) { return a < b; }\n",
                                 "foo.c": lib["foo.c"], "sys/s.h": "\n",
                                 "main.c": "int used(void);\nint lt(int, int);\n"
                                           "int main(void) { return used() && lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n"})
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", "$CC -c used.c unused.c && ar rcs libu.a used.o unused.o && $CC -isystem sys main.c foo.c -L. -lu -o app",
               "--test-cmd", "./app", "foo.c", "unused.c"])
    rp = json.loads(res.stdout) if res.stdout.strip() else None
    assert res.returncode in (0, 2) and rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
        (res.returncode, rp and rp.get("error"), rp and rp["summary"], res.stderr[-600:])
    # An instrumented archive found through the 70th -L directory
    files = dict(lib)
    root = project("many-L", files)
    for k in range(70):
        os.makedirs(os.path.join(root, f"L{k}"))
    ldirs = " ".join(f"-LL{k}" for k in range(70))
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
               "--build-cmd", f"$CC -isystem sys -c foo.c bar.c helper.c && ar rcs L69/libf.a foo.o && $CC main.c bar.o helper.o {ldirs} -lf -o app",
               "--test-cmd", "./app", "foo.c"])
    rp = json.loads(res.stdout) if res.stdout.strip() else None
    assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
        (rp and rp.get("error"), rp and rp["summary"], res.stderr[-600:])
    print("[cli] S26 dependency files as the plain build writes them, archive members left out, many -L directories.")



# --- D37: the sanitizer build re-runs every survivor or says why not -----------------------------
def section_d37():
    san = "-std=c11 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
    probe = project("d37-probe", {"p.c": "int main(void) { return 0; }\n"})
    if subprocess.run(f"{real_cc()} {san} p.c -o p && ./p", shell=True, cwd=probe, capture_output=True).returncode:
        print("[cli] S26 D37: SKIPPED (no ASan here)")
        return
    root = project("d37", {
        "f.c": "#include <stdlib.h>\n#include <string.h>\n"
               "char *dup(const char *s, size_t len) {\n"
               "  char *b = malloc(len + 1);\n"
               "  if (!b) return 0;\n"
               "  memcpy(b, s, len);\n"
               "  b[len] = 0;\n"
               "  return b;\n"
               "}\n"
               "int at(const int *a, int n, int i) {\n"
               "  if (i <\n      n) return a[i];\n"
               "  return -1;\n"
               "}\n",
        "t.c": "#include <stdlib.h>\n#include <string.h>\n"
               "char *dup(const char *s, size_t len);\nint at(const int *a, int n, int i);\n"
               "int main(void) {\n"
               "  char *d = dup(\"abc\", 3);\n"
               "  int ok = d && memcmp(d, \"abc\", 3) == 0;\n"
               "  free(d);\n"
               "  int a[4] = {1, 2, 3, 4};\n"
               "  ok = ok && at(a, 4, 0) == 1 && at(a, 4, 9) == -1;\n"
               "  return ok ? 0 : 1;\n"
               "}\n"})
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--full",
               "--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app",
               "--sanitizer-build-cmd", f"$CC {san} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
               # a busy machine starts the sanitizer build of a test late
               "--sanitizer-scope", "all", "--timeout", "60", "f.c"])
    rp = json.loads(res.stdout) if res.stdout.strip() else None
    assert rp and rp["evaluation"] == "complete", (res.returncode, rp and rp.get("error"), res.stderr[-600:])
    sm = rp["summary"]
    alloc = [f for f in rp["findings"] if f["line"] == 4 and f["original"] == "len + 1"]
    # both mutants make the buffer short: killed, in the sanitizer build when the plain one passes
    assert {f["replacement"] for f in alloc} == {"len - 1", "(len)"} and \
        all(f["verdict"] == "killed" for f in alloc) and any(f["evidence"] == "sanitizer" for f in alloc), \
        [(f["line"], f["original"], f["replacement"], f["verdict"], f.get("evidence")) for f in rp["findings"]]
    survivors = [f for f in rp["findings"] if f.get("sanitizer")]
    skipped = [f for f in survivors if f["sanitizer"] == "skipped"]
    assert skipped and all(f.get("sanitizer_skip_reason") for f in skipped), survivors
    assert sm["sanitizer_skipped"] == len(skipped), (sm, len(skipped))
    # every survivor of a run without the sanitizer build is, by id, killed there or re-run there or
    # skipped with a reason; the comparison over two lines (i <\n n) is the one skipped for its margin
    plain = json.loads(run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--full",
                            "--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app", "f.c"]).stdout)
    by_id = {f["id"]: f for f in rp["findings"]}
    not_survived = ("killed", "non-viable", "unreached", "ignored", "timeout", "error", "incomplete")
    plain_surv = [f for f in plain["findings"] if f["verdict"] not in not_survived]
    assert plain_surv, plain["summary"]
    for f in plain_surv:
        g = by_id.get(f["id"])
        assert g and (g.get("evidence") == "sanitizer" or g.get("sanitizer")), (f["id"], f["original"], f["replacement"], g)
    assert {(f["line"], f["rule"]) for f in skipped} == {(11, "comparison-margin")}, \
        [(f["line"], f["rule"], f["original"], f.get("sanitizer_skip_reason")) for f in skipped]
    text = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "text", "--full",
                "--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app",
                "--sanitizer-build-cmd", f"$CC {san} f.c t.c -o app_san", "--sanitizer-test-cmd", "./app_san",
                "--sanitizer-scope", "all", "f.c"])
    assert f"{len(skipped)} not re-run" in text.stdout, text.stdout[-800:]
    print("[cli] S26 the sanitizer build re-runs a short allocation; skipped survivors are counted with reasons.")



# --- D38: where the time went ---------------------------------------------------------------------
def section_d38():
    root = project("phases", {"f.c": "int lt(int a, int b) { return a < b; }\n",
                              "t.c": "int lt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n"})
    # comparisons only: t.c then has no mutant
    args = [tmtc, "analyze", "--dir", root, "--no-config", "--rule", "comparison-boundary", "--rule", "comparison-negation",
            "--build-cmd", "$CC f.c t.c -o app", "--test-cmd", "sleep 0.3; ./app", "f.c"]
    res = run(args + ["--format", "json"])
    sm = json.loads(res.stdout)["summary"]
    ph = sm["phases"]
    assert set(ph) == {"setup_sec", "baseline_build_sec", "baseline_test_sec", "mutants_sec", "sanitizer_sec"}, ph
    # the baseline is part of the setup; the parts add up to the total
    assert ph["baseline_test_sec"] >= 0.3 and ph["setup_sec"] >= ph["baseline_build_sec"] + ph["baseline_test_sec"] - 0.01, ph
    assert ph["mutants_sec"] > 0 and ph["sanitizer_sec"] == 0, ph
    assert abs(ph["setup_sec"] + ph["mutants_sec"] + ph["sanitizer_sec"] - sm["duration_sec"]) < 0.5, (ph, sm["duration_sec"])
    text = run(args + ["--format", "text"]).stdout
    assert re.search(r"^time: [0-9.]+s before the mutants \(baseline build [0-9.]+s, tests [0-9.]+s\), [0-9.]+s on the mutants$",
                     text, re.M), text[-600:]
    # no mutant run (--report-only, a file with no site): all of it before the mutants
    for extra, target in ((["--report-only"], "f.c"), ([], "t.c")):
        sm = json.loads(run(args[:-1] + extra + ["--format", "json", target]).stdout)["summary"]
        ph = sm["phases"]
        assert ph["mutants_sec"] == 0 and ph["setup_sec"] >= ph["baseline_test_sec"] >= 0.3 * (target == "f.c"), (extra, ph)
        assert abs(ph["setup_sec"] - sm["duration_sec"]) < 0.5, (extra, ph, sm["duration_sec"])
    # test files and the whole suite both run in the baseline: both are its test time
    root2 = project("phases-files", {"f.c": "int lt(int a, int b) { return a < b; }\n",
                                     "t.c": "int lt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n",
                                     "tests/a.t": ""})
    sm = json.loads(run([tmtc, "analyze", "--dir", root2, "--no-config", "--format", "json", "--full",
                         "--build-cmd", "$CC f.c t.c -o app", "--test-cmd", "sleep 0.4; ./app",
                         "--test-files", "tests/*.t", "--test-file-cmd", "sleep 0.3; ./app", "f.c"]).stdout)["summary"]
    assert sm["phases"]["baseline_test_sec"] >= 0.7, sm["phases"]
    # every mutant taken from a checkpoint: none runs
    ck = os.path.join(root2, "ck.jsonl")
    base = [tmtc, "analyze", "--dir", root2, "--no-config", "--format", "json", "--build-cmd", "$CC f.c t.c -o app",
            "--test-cmd", "./app", "--checkpoint", ck, "f.c"]
    run(base)
    ph = json.loads(run(base).stdout)["summary"]["phases"]
    assert ph["mutants_sec"] == 0 and ph["setup_sec"] > 0, ph
    # a baseline that runs past its limit: its time is the run's, before the mutants
    rp = json.loads(run([tmtc, "analyze", "--dir", root2, "--no-config", "--format", "json", "--build-cmd",
                         "$CC f.c t.c -o app", "--test-cmd", "sleep 3", "--baseline-timeout", "1", "f.c"]).stdout)
    sm = rp["summary"]
    assert rp["evaluation"] == "baseline-failed" and sm["duration_sec"] >= 1 and \
        abs(sm["phases"]["setup_sec"] - sm["duration_sec"]) < 0.01, sm
    print("[cli] S26 the report says where the time went.")



# --- D39: a target written as a line range ---------------------------------------------------------
def section_d39():
    files = {"a.c": "int f(int a) {\n  return a < 3;\n}\nint g(int b) {\n  return b > 4;\n}\n",
             "t.c": "int f(int);\nint g(int);\nint main(void) { return f(1) && !f(3) && g(5) && !g(4) ? 0 : 1; }\n"}
    root = project("range-target", files)
    for target, lines in (("a.c:1-3", "1-3"), ("a.c:2", "2")):
        for sub in ("analyze", "list"):
            args = [tmtc, sub, "--dir", root, "--no-config", "--format", "json"]
            if sub == "analyze":
                args += ["--build-cmd", "$CC a.c t.c -o app", "--test-cmd", "./app"]
            res = run(args + [target])
            assert res.returncode == 1 and not res.stdout.strip() and f"use --lines {target}" in res.stderr and \
                f"lines {lines} of a.c" in res.stderr, (sub, target, res.returncode, res.stdout[:300], res.stderr[-400:])
    # [ is a letter in a target path (only * and ? are globs): a range after it is caught too
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json", "report[debug].c:10"])
    assert res.returncode == 1 and "use --lines report[debug].c:10" in res.stderr, (res.returncode, res.stderr[-300:])
    # a file whose name is written so is no error (named by a path; not a C source by its name)
    with open(os.path.join(root, "b.c:7"), "w") as f:
        f.write("int h(int c) { return c < 1; }\n")
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json", "b.c:7"])
    assert res.returncode == 0 and "--lines" not in res.stderr, (res.returncode, res.stderr[-400:])
    # --lines takes it
    res = run([tmtc, "list", "--dir", root, "--no-config", "--format", "json", "--lines", "a.c:1-3"])
    rp = json.loads(res.stdout)
    assert res.returncode == 0 and {f["line"] for f in rp["findings"]} == {2}, (res.returncode, rp["findings"][:3])
    print("[cli] S26 a target written as a line range that names no file points to --lines.")


# --- D40: a logical chain written over several lines, built with -Werror=misleading-indentation -----
def section_d40():
    # The probe of a && / || writes its operands into if statements. The line breaks between the
    # operands move into those statements (the lines after keep their numbers), and an unbraced if
    # followed by a statement on the next line is what -Wmisleading-indentation reports.
    # PICT multiline_logic.tsv: operator x number of terms x where the line breaks x the context
    for i, row in enumerate(rows("multiline_logic.tsv")):
        is_and, n = row["Op"] == "and", int(row["Terms"])
        op = "&&" if is_and else "||"
        # || of x == k is true for x in 1..n; && of x != k is true for x outside 1..n
        terms = [f"t{k}(x)" for k in range(1, n + 1)]
        if row["Break"] == "after_op":
            expr = f" {op}\n           ".join(terms)
        elif row["Break"] == "before_op":
            expr = f"\n           {op} ".join(terms)
        else:
            expr = f" {op} ".join(t.replace("(x)", "(\n             x)") for t in terms)
        body = {"return": f"    return {expr};\n",
                "unbraced_if_body": f"    if (x >= 0)\n        return {expr};\n    return 0;\n",
                "if_condition": f"    if ({expr})\n        return 1;\n    return 0;\n",
                "initializer": f"    int r = {expr};\n    return r;\n"}[row["Context"]]
        cmp = "!=" if is_and else "=="
        src = "".join(f"int t{k}(int x) {{ return x {cmp} {k}; }}\n" for k in range(1, n + 1))
        src += "int chain(int x) {\n" + body + "}\n"
        line_after = src.count("\n") + 1
        src += "int line_after(void) { return __LINE__; }\n"
        checks = " && ".join(f"chain({x}) == {int((x < 1 or x > n) if is_and else (1 <= x <= n))}" for x in range(5))
        test = ("int chain(int); int line_after(void);\n"
                f"int main(void) {{ return {checks} && line_after() == {line_after} ? 0 : 1; }}\n")
        root = project(f"multiline-logic-{i}", {"f.c": src, "t.c": test})
        build = "$CC -Wall -Werror -Wmisleading-indentation -c f.c -o f.o && $CC t.c f.o -o app"
        res = run([tmtc, "--dir", root, "--no-config", "--format", "json", "--full",
                   "--build-cmd", build, "--test-cmd", "./app", "f.c"])
        rp = json.loads(res.stdout)
        sm = rp["summary"]
        assert res.returncode in (0, 2) and rp["evaluation"] == "complete" and sm["incomplete"] == 0 and \
            "misleading" not in res.stderr, (row, res.returncode, sm, res.stderr[-600:])
        logic = [f for f in rp["findings"] if f["rule"] in ("logical-op", "logical-operand")]
        # each operator: its swap and two operand mutants, judged by the probe
        assert sum(f["rule"] == "logical-op" for f in logic) == n - 1 and len(logic) == 3 * (n - 1), \
            (row, [(f["line"], f["rule"], f["original"]) for f in logic])
        assert all(f["verdict"] == "killed" and f["evidence"] == "replayed" for f in logic), \
            (row, [(f["line"], f["rule"], f["verdict"], f["evidence"], f.get("detail")) for f in logic])
    print("[cli] S26 logical chains over several lines are instrumented under -Werror=misleading-indentation.")


only = {t for t in os.environ.get("S26_ONLY", "").split(",") if t}
for tag, fn in (("D1", section_d1), ("D2", section_d2), ("D3", section_d3), ("D8/D9", section_d8_d9), ("D4", section_d4), ("D5", section_d5), ("D6", section_d6), ("D13", section_d13), ("D14", section_d14), ("D15", section_d15), ("D17", section_d17), ("D19", section_d19), ("D20", section_d20), ("D21", section_d21), ("D22", section_d22), ("D23", section_d23), ("D24", section_d24), ("D25", section_d25), ("D26", section_d26), ("D27", section_d27), ("D28", section_d28), ("D29", section_d29), ("D30", section_d30), ("D31", section_d31), ("D32", section_d32), ("D33", section_d33), ("D34", section_d34), ("D35", section_d35), ("D36", section_d36), ("D37", section_d37), ("D38", section_d38), ("D39", section_d39), ("D40", section_d40)):
    if not only or any(t in only for t in tag.split("/")):
        fn()
