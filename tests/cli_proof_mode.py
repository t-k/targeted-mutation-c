#!/usr/bin/env python3
"""Tests for proof-judged mutant features and --source-only + --mutators composition.

Covers:
1. PICT matrix verification/pict/proof_mode_options.tsv (27 rows):
   --source-only combined with --mutators (before/after), --test-killed-exit / --test-error-exit,
   and test outcomes (pass, exit 1/2/19/127, SIGTERM).
2. stdbool.h return true/false mutated by return-value.
3. macro-swap rule (full/source-only only, same-file function-like macros of same arity).
4. list output per-line macro_generated counts (JSON and text).
5. --source-only + --clone-exclude runs unmutated baseline test only once (in build copy).
6. Invalid --test-killed-exit / --test-error-exit configurations rejected.
"""

import csv
import json
import os
import shutil
import subprocess
import sys
import tempfile

tmtc = os.path.abspath(sys.argv[1])
repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
pict_path = os.path.join(repo_root, "verification", "pict", "proof_mode_options.tsv")
scratch = tempfile.mkdtemp(prefix="tmtc-proof-mode-")


def run(args, cwd=None):
    return subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


try:
    # 1. PICT 27-row matrix: Profile x SourceOnly x ExitFilter x TestOutcome
    with open(pict_path, newline="") as f:
        rows = list(csv.DictReader(f, delimiter="\t"))
    assert len(rows) == 27, f"expected 27 PICT rows, got {len(rows)}"

    base_proj = os.path.join(scratch, "pict-proj")
    write(os.path.join(base_proj, "m.c"), """\
int f(int x) {
    if (x < 10) return x + 1;
    return 0;
}
""")
    write(os.path.join(base_proj, "main.c"), """\
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
int f(int x);
int main(void) {
    int r1 = f(5), r2 = f(10);
    if (r1 == 6 && r2 == 0) return 0;
    const char *mode = getenv("OUTCOME_MODE");
    if (!mode || !mode[0]) return 1;
    if (mode[0] == 'p') return 0;
    if (mode[0] == 's') { raise(SIGTERM); return 1; }
    return atoi(mode);
}
""")

    for idx, row in enumerate(rows):
        proj = os.path.join(scratch, f"row-{idx}")
        shutil.copytree(base_proj, proj)
        prof = row["Profile"]
        so = row["SourceOnly"]
        ef = row["ExitFilter"]
        out = row["TestOutcome"]

        args = [tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--quiet"]
        if so == "before":
            args.append("--source-only")
        if prof != "none":
            args += ["--mutators", prof]
        if so == "after":
            args.append("--source-only")
        if ef == "killed_19":
            args += ["--test-killed-exit", "19"]
        elif ef == "error_2":
            args += ["--test-error-exit", "2"]

        # When source_only is active, build command doesn't even need CC to be tmt-cc,
        # but using $CC works for both probe and source-only modes.
        mode_map = {
            "pass": "p",
            "exit_1": "1",
            "exit_2": "2",
            "exit_19": "19",
            "exit_127": "127",
            "sigterm": "s",
        }
        test_cmd = f"OUTCOME_MODE={mode_map[out]} ./app"
        args += ["--build-cmd", "$CC -std=c11 m.c main.c -o app", "--test-cmd", test_cmd, "m.c"]
        res = run(args)
        rep = json.loads(res.stdout)
        findings = rep["findings"]
        assert findings, f"row {idx} {row}: no findings; stderr={res.stderr}"

        rules = {fd["rule"] for fd in findings}
        if prof == "targeted":
            assert "arithmetic-op" in rules and "return-value" not in rules, (idx, row, rules)
        elif prof == "logic":
            assert "integer-threshold" not in rules and "return-value" not in rules, (idx, row, rules)
        elif prof == "full" or (prof == "none" and so != "off"):
            assert "arithmetic-op" in rules and "return-value" in rules, (idx, row, rules)

        if so != "off":
            assert rep["summary"]["source_replays"] > 0, (idx, row, rep["summary"])
            assert rep["summary"]["probe_replays"] == 0, (idx, row, rep["summary"])

        # Check verdict classification on mutated runs
        if out == "pass":
            assert rep["summary"]["killed"] == 0 and rep["summary"]["survived"] > 0, (idx, row, rep["summary"])
        elif out == "exit_127":
            if ef != "none" or so != "off":
                assert rep["summary"]["incomplete"] > 0 and rep["summary"]["killed"] == 0, (idx, row, rep["summary"])
            else:
                assert rep["summary"]["incomplete"] > 0 or rep["summary"]["killed"] > 0, (idx, row, rep["summary"])
        elif ef == "killed_19":
            if out == "exit_19":
                assert rep["summary"]["killed"] > 0 and rep["summary"]["incomplete"] == 0, (idx, row, rep["summary"])
            else:
                assert rep["summary"]["killed"] == 0 and rep["summary"]["incomplete"] > 0, (idx, row, rep["summary"])
                assert any(fd["verdict"] == "error" for fd in findings), (idx, row, findings)
        elif ef == "error_2":
            if out == "exit_2":
                assert rep["summary"]["killed"] == 0 and rep["summary"]["incomplete"] > 0, (idx, row, rep["summary"])
                assert any(fd["verdict"] == "error" and "test-error-exit" in (fd.get("detail") or "")
                           for fd in findings), (idx, row, findings)
            else:
                assert rep["summary"]["killed"] > 0, (idx, row, rep["summary"])
        else:
            assert rep["summary"]["killed"] > 0, (idx, row, rep["summary"])

    print(f"[cli] PICT proof_mode_options ({len(rows)} rows) verified.")

    # 1b. Explicitly verify --source-only --mutators targeted with a build command that ignores CC
    nocc_proj = os.path.join(scratch, "nocc")
    write(os.path.join(nocc_proj, "k.c"), "int g(int x) { if (x < 5) return x + 1; return 0; }\n")
    res = run([tmtc, "analyze", "--dir", nocc_proj, "--no-config", "--source-only", "--mutators", "targeted",
               "--build-cmd", "true", "--test-cmd", "true", "--format", "json", "--quiet", "k.c"])
    rep = json.loads(res.stdout)
    assert rep["evaluation"] == "complete", (res.returncode, rep, res.stderr)
    rules = {fd["rule"] for fd in rep["findings"]}
    assert rules == {"comparison-boundary", "comparison-negation", "integer-threshold", "arithmetic-op",
                     "guard-outcome"}, rules
    print("[cli] --source-only --mutators targeted without CC instrumentation verified.")

    # 2. stdbool.h return true/false + macro-swap + list per-line macro_generated
    macro_proj = os.path.join(scratch, "macro-proj")
    write(os.path.join(macro_proj, "scan.c"), """\
#include <stdbool.h>
#define PJ_EMU_RES(x) ((x) + 1)
#define PJ_TEN_RES(x) ((x) + 2)
#define GONE_RES(x) ((x) + 3)
#undef GONE_RES
#define REDEF_RES(x) ((x) + 4)
#undef REDEF_RES
#define REDEF_RES(a, b) ((a) + (b))
#define UNRELATED(a, b) ((a) + (b))
#define BIG_CHECK(v) ((v) > 3)

bool check_flag(int x) {
    if (BIG_CHECK(x)) return true;
    return false;
}

int route(int x) {
    return PJ_EMU_RES(x);
}
""")
    # list in full mode (JSON)
    res = run([tmtc, "list", "--dir", macro_proj, "--no-config", "--full", "--format", "json", "scan.c"])
    assert res.returncode == 0, res.stderr
    rep = json.loads(res.stdout)
    findings = rep["findings"]
    ret_bool = [(fd["original"], fd["replacement"]) for fd in findings if fd["rule"] == "return-value"]
    assert ("true", "false") in ret_bool and ("false", "true") in ret_bool, ret_bool
    swaps = [(fd["original"], fd["replacement"]) for fd in findings if fd["rule"] == "macro-swap"]
    assert ("PJ_EMU_RES(x)", "PJ_TEN_RES(x)") in swaps, swaps
    assert all("UNRELATED" not in r and "GONE_RES" not in r and "REDEF_RES" not in r for _, r in swaps), swaps
    mg_lines = rep["scan"].get("macro_generated_lines", [])
    assert any(item["file"] == "scan.c" and item["line"] == 13 and item["count"] >= 1 for item in mg_lines), mg_lines

    # list in targeted mode must NOT produce macro-swap
    res_t = run([tmtc, "list", "--dir", macro_proj, "--no-config", "--mutators", "targeted", "--format", "json", "scan.c"])
    rep_t = json.loads(res_t.stdout)
    assert all(fd["rule"] != "macro-swap" for fd in rep_t["findings"]), rep_t["findings"]

    # list in text mode prints per-line macro-generated summary
    res_txt = run([tmtc, "list", "--dir", macro_proj, "--no-config", "--full", "--format", "text", "scan.c"])
    assert res_txt.returncode == 0, res_txt.stderr
    assert "macro-generated (not mutated):" in res_txt.stdout and "scan.c:13" in res_txt.stdout, res_txt.stdout

    # analyze --full --rule macro-swap (via tmt-cc SITE2 manifest) must preserve and judge macro-swap
    write(os.path.join(macro_proj, "main.c"), "int route(int x); int main(void){ return route(1) == 2 ? 0 : 1; }\n")
    res_ms = run([tmtc, "analyze", "--dir", macro_proj, "--no-config", "--full", "--rule", "macro-swap",
                  "--build-cmd", "$CC -std=c11 scan.c main.c -o app", "--test-cmd", "./app",
                  "--format", "json", "--quiet", "scan.c"])
    rep_ms = json.loads(res_ms.stdout)
    assert rep_ms["evaluation"] == "complete" and rep_ms["summary"]["killed"] >= 1, (res_ms.returncode, rep_ms)
    assert any(fd["rule"] == "macro-swap" and fd["replacement"] == "PJ_TEN_RES(x)" for fd in rep_ms["findings"]), rep_ms["findings"]
    print("[cli] stdbool return-value, macro-swap (list + analyze SITE2 + #undef/redef), and list macro_generated_lines verified.")

    # 3. --source-only + --clone-exclude runs unmutated test only once (in build copy),
    # and on full checkpoint resume still runs the unmutated baseline test once
    ce_proj = os.path.join(scratch, "ce-once")
    os.makedirs(os.path.join(ce_proj, "ignored_dir"), exist_ok=True)
    write(os.path.join(ce_proj, "ignored_dir", "junk.txt"), "x\n")
    write(os.path.join(ce_proj, "a.c"), "int f(int x) { return x < 3 ? 1 : 0; }\n")
    write(os.path.join(ce_proj, "main.c"), "int f(int); int main(void){ return (f(2)==1 && f(3)==0) ? 0 : 1; }\n")
    log_file = os.path.join(scratch, "unmutated_runs.log")
    ckpt_file = os.path.join(scratch, "ce.ckpt")
    # Record every invocation whose a.c is unmutated
    test_script = f'if grep -q "x < 3" a.c; then echo "$PWD" >> "{log_file}"; fi; ./app'
    ce_args = [tmtc, "analyze", "--dir", ce_proj, "--no-config", "--source-only", "--mutators", "targeted",
               "--clone-exclude", "ignored_dir", "--checkpoint", ckpt_file,
               "--build-cmd", "$CC -std=c11 a.c main.c -o app",
               "--test-cmd", test_script, "--format", "json", "--quiet", "a.c"]
    res = run(ce_args)
    rep = json.loads(res.stdout)
    assert rep["evaluation"] == "complete" and rep["summary"]["killed"] > 0, (res.returncode, rep, res.stderr)
    with open(log_file) as f:
        unmutated_pwds = [line.strip() for line in f if line.strip()]
    assert len(unmutated_pwds) == 1 and "iso-" in unmutated_pwds[0], f"expected 1 copy run, got {unmutated_pwds}"

    # Full checkpoint resume: must still run baseline once in the build copy (same environment as first run)
    open(log_file, "w").close()
    res2 = run(ce_args)
    rep2 = json.loads(res2.stdout)
    assert rep2["evaluation"] == "complete" and rep2["summary"]["killed"] == rep["summary"]["killed"], (res2.returncode, rep2)
    with open(log_file) as f:
        resumed_pwds = [line.strip() for line in f if line.strip()]
    assert len(resumed_pwds) == 1 and "iso-" in resumed_pwds[0], f"expected 1 copy run on full checkpoint resume, got {resumed_pwds}"

    # Changing --test-killed-exit must mismatch checkpoint fingerprint
    res3 = run(ce_args + ["--test-killed-exit", "1"])
    rep3 = json.loads(res3.stdout)
    assert res3.returncode == 1 and rep3["evaluation"] == "baseline-failed" and "fingerprint mismatch" in rep3.get("error", ""), \
        (res3.returncode, rep3)
    print("[cli] --source-only + --clone-exclude single baseline, full resume check, and exit-filter fingerprint verified.")

    # 4. Invalid --test-killed-exit / --test-error-exit options rejected
    for bad_args in (
        ["--test-killed-exit", "0"],
        ["--test-killed-exit", "126"],
        ["--test-killed-exit", "1,"],
        ["--test-killed-exit", "abc"],
        ["--test-killed-exit", "1", "--test-error-exit", "2"],
    ):
        r = run([tmtc, "list", "--dir", ce_proj, "--no-config", *bad_args, "a.c"])
        assert r.returncode == 1, (bad_args, r.returncode, r.stderr)
    print("[cli] --test-killed-exit / --test-error-exit validation verified.")

finally:
    shutil.rmtree(scratch, ignore_errors=True)
