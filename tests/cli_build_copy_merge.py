#!/usr/bin/env python3
"""PICT matrix for build-copy merging (verification/pict/build_copy_merge.tsv).

One source linked into several executables must yield one finding per source mutant,
carrying the strongest verdict any copy produced.

Usage: cli_build_copy_merge.py <tmtc> <scratch dir> <pict tsv>
"""
import csv
import json
import os
import subprocess
import sys

tmtc, scratch, pict_tsv = sys.argv[1], sys.argv[2], sys.argv[3]

LIB = "int is_adult(int age) {\n  return age >= 18;\n}\n"
STRONG_MAIN = (
    "int is_adult(int age);\n"
    "int main(void) { return (is_adult(17) == 0 && is_adult(18) == 1 && is_adult(19) == 1) ? 0 : 1; }\n"
)
WEAK_MAIN = "int is_adult(int age);\nint main(void) { return is_adult(30) == 1 ? 0 : 1; }\n"


def write_project(proj, mains):
    os.makedirs(proj, exist_ok=True)
    with open(os.path.join(proj, "lib.c"), "w") as f:
        f.write(LIB)
    for i, body in enumerate(mains, 1):
        with open(os.path.join(proj, f"main{i}.c"), "w") as f:
            f.write(body)
    return " && ".join(f"$CC -std=c11 lib.c main{i}.c -o bin{i}" for i in range(1, len(mains) + 1))


def analyze(proj, build_cmd, test_cmd, extra):
    cmd = [tmtc, "analyze", "--dir", proj, "--no-config", "--build-cmd", build_cmd,
           "--test-cmd", test_cmd, "--format", "json", "--quiet"] + extra + ["lib.c"]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    assert res.stdout.strip(), f"no report: rc={res.returncode} stderr={res.stderr}"
    return res.returncode, json.loads(res.stdout)


def verdict_map(report):
    keys = [(f["file"], f["line"], f["col"], f["replacement"]) for f in report["findings"]]
    assert len(keys) == len(set(keys)), f"duplicate findings for one source mutant: {report['findings']}"
    ids = [f["id"] for f in report["findings"]]
    assert len(ids) == len(set(ids)), ids
    return {f["id"]: f["verdict"] for f in report["findings"]}


def test_cmd_for(runs, copies):
    if runs == "none":
        return "true"
    if runs == "first_only":
        return "./bin1"
    if runs == "last_only":
        return f"./bin{copies}"
    return " && ".join(f"./bin{i}" for i in range(1, copies + 1))


def run_row(idx, row):
    copies = int(row["Copies"])
    main = STRONG_MAIN if row["Outcome"] == "killed" else WEAK_MAIN
    extra = ["--jobs", row["Jobs"]]
    if row["Eval"] == "source_only":
        extra += ["--source-only"]
    if row["VerifyUnreached"] == "yes":
        extra += ["--verify-unreached"]

    # Oracle: the same source and test built as a single executable
    ref_proj = os.path.join(scratch, f"row{idx}_ref")
    ref_test = "true" if row["TestRuns"] == "none" else "./bin1"
    ref_rc, ref = analyze(ref_proj, write_project(ref_proj, [main]), ref_test, extra)
    ref_map = verdict_map(ref)
    assert ref_map, ref

    proj = os.path.join(scratch, f"row{idx}")
    build_cmd = write_project(proj, [main] * copies)
    test_cmd = test_cmd_for(row["TestRuns"], copies)
    if row["Checkpoint"] != "none":
        extra = extra + ["--checkpoint", os.path.join(proj, "ckpt.tsv")]
    rc, rep = analyze(proj, build_cmd, test_cmd, extra)
    ctx = f"{row}\nrc={rc} ref_rc={ref_rc}\nreport={json.dumps(rep)}\nref={json.dumps(ref)}"

    got = verdict_map(rep)
    assert rc == ref_rc, ctx
    assert got == ref_map, ctx
    assert rep["summary"]["sites"] == ref["summary"]["sites"], ctx
    assert rep["summary"]["mutants_total"] == ref["summary"]["mutants_total"], ctx
    for key in ("killed", "survived", "unreached", "incomplete"):
        assert rep["summary"][key] == ref["summary"][key], ctx
    if row["TestRuns"] != "none" and row["Eval"] == "probe":
        assert rep["summary"]["unreached"] == 0, ctx
        assert "unreached" not in got.values(), ctx
    # --source-only scans each source file once, so copies only exist for probe builds
    if copies > 1 and row["Eval"] == "probe":
        assert rep["summary"]["merged_build_copies"] >= len(ref_map), ctx
        assert all(f.get("build_copies") == copies for f in rep["findings"]), ctx
    else:
        assert rep["summary"]["merged_build_copies"] == 0, ctx
        assert all("build_copies" not in f for f in rep["findings"]), ctx

    if row["Checkpoint"] == "resume":
        rc2, rep2 = analyze(proj, build_cmd, test_cmd, extra)
        ctx2 = f"{ctx}\nresume rc={rc2} report={json.dumps(rep2)}"
        assert rc2 == rc, ctx2
        assert verdict_map(rep2) == got, ctx2
        if row["TestRuns"] != "none":
            assert rep2["summary"]["probe_replays"] == 0, ctx2
            assert rep2["summary"]["source_replays"] == 0, ctx2


def test_strongest_copy_wins():
    """Copies executed by tests of different strength: killed by any copy means killed, in either order."""
    for name, mains in (("weak_then_strong", [WEAK_MAIN, STRONG_MAIN]), ("strong_then_weak", [STRONG_MAIN, WEAK_MAIN])):
        proj = os.path.join(scratch, name)
        build_cmd = write_project(proj, mains)
        extra = ["--checkpoint", os.path.join(proj, "ckpt.tsv")]
        rc, rep = analyze(proj, build_cmd, "./bin1 && ./bin2", extra)
        got = verdict_map(rep)
        ctx = f"{name} rc={rc} report={json.dumps(rep)}"
        assert rc == 0, ctx
        assert got and set(got.values()) == {"killed"}, ctx
        assert all(f["build_copies"] == 2 for f in rep["findings"]), ctx
        # Resume must reuse the merged rows instead of re-attributing one copy's verdict to another
        rc2, rep2 = analyze(proj, build_cmd, "./bin1 && ./bin2", extra)
        assert rc2 == 0 and verdict_map(rep2) == got, f"{ctx}\nresume={json.dumps(rep2)}"
        assert rep2["summary"]["probe_replays"] == 0, json.dumps(rep2)
        with open(os.path.join(proj, "ckpt.tsv")) as f:
            rows = [line.split("\t")[1] for line in f if line.startswith("RES\t")]
        assert len(rows) == len(set(rows)) == len(got), rows


def test_text_report_names_copies():
    proj = os.path.join(scratch, "text_note")
    build_cmd = write_project(proj, [WEAK_MAIN, WEAK_MAIN])
    res = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--build-cmd", build_cmd,
                          "--test-cmd", "./bin1", "--format", "text", "lib.c"],
                         capture_output=True, text=True, timeout=300)
    ctx = f"rc={res.returncode}\nstdout={res.stdout}\nstderr={res.stderr}"
    assert res.returncode == 2, ctx
    assert "source compiled into 2 objects" in res.stdout, ctx
    assert " 0 unreached" in res.stdout, ctx
    assert "duplicate mutant copie(s)" in res.stderr, ctx


with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert len(rows) >= 10, f"unexpectedly small PICT table: {len(rows)}"
for idx, row in enumerate(rows, 1):
    run_row(idx, row)
test_strongest_copy_wins()
test_text_report_names_copies()
print(f"[cli] S16 build-copy merge PICT matrix ({len(rows)} cases) + strongest-copy/resume/text checks verified.")
