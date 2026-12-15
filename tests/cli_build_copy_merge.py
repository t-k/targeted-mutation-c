#!/usr/bin/env python3
"""PICT matrix for build-copy merging (verification/pict/build_copy_merge.tsv).

One source linked into several executables must yield one finding per source mutant, with the
verdict the real source mutation (which changes every copy at once) would get.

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
    assert "comparison-margin mutant(s) not evaluated" not in res.stderr, res.stderr
    assert res.stdout.strip(), f"no report: rc={res.returncode} stderr={res.stderr}"
    return res.returncode, json.loads(res.stdout)


def verdict_map(report):
    keys = [(f["file"], f["line"], f["col"], f["replacement"]) for f in report["findings"]]
    assert len(keys) == len(set(keys)), f"duplicate findings for one source mutant: {report['findings']}"
    ids = [f["id"] for f in report["findings"]]
    assert len(ids) == len(set(ids)), ids
    return {f["id"]: f["verdict"] for f in report["findings"]}


SURVIVORS = {"input-gap", "assertion-gap", "probed-survivor", "source-survivor"}


def verdict_class(verdict):
    return "survived" if verdict in SURVIVORS else verdict


def class_map(vmap):
    return {mid: verdict_class(v) for mid, v in vmap.items()}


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
    assert class_map(got) == class_map(ref_map), ctx
    # One reached copy at most: its probe verdict is the source verdict, name included
    if row["TestRuns"] != "all" and row["VerifyUnreached"] == "no":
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


def test_copies_with_tests_of_different_strength():
    """Both copies run: the source mutant is killed when either binary's test fails, in either order."""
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
        rc2, rep2 = analyze(proj, build_cmd, "./bin1 && ./bin2", extra)
        assert rc2 == 0 and verdict_map(rep2) == got, f"{ctx}\nresume={json.dumps(rep2)}"
        assert rep2["summary"]["probe_replays"] == 0 and rep2["summary"]["source_replays"] == 0, json.dumps(rep2)
        with open(os.path.join(proj, "ckpt.tsv")) as f:
            rows = [line.split("\t")[1] for line in f if line.startswith("RES\t")]
        assert len(rows) == len(set(rows)) == len(got), rows


PRINT_MAIN = (
    "#include <stdio.h>\n"
    "int is_adult(int age);\n"
    'int main(void) { printf("%d%d%d\\n", is_adult(17), is_adult(18), is_adult(19)); return 0; }\n'
)


def test_cross_binary_oracle_is_not_a_kill():
    """A test that compares two executables' outputs. Mutating one copy alone makes them disagree,
    but the real source mutation changes both and passes: it must be reported as a survivor."""
    proj = os.path.join(scratch, "cross_binary")
    build_cmd = write_project(proj, [PRINT_MAIN, PRINT_MAIN])
    rc, rep = analyze(proj, build_cmd, 'test "$(./bin1)" = "$(./bin2)"', [])
    got = verdict_map(rep)
    ctx = f"rc={rc} report={json.dumps(rep)}"
    assert got and "killed" not in got.values(), ctx
    assert set(class_map(got).values()) == {"survived"}, ctx
    assert rc == 2, ctx
    assert rep["summary"]["probe_replays"] == 0, ctx


def test_same_binary_name_in_two_directories():
    """`-o app` run in two directories is two binaries: both copies must be known, or the second
    link's manifest replaces the first and a one-copy probe is trusted again."""
    proj = os.path.join(scratch, "same_name")
    write_project(proj, [PRINT_MAIN, PRINT_MAIN])
    build_cmd = ("mkdir -p a b && (cd a && $CC -std=c11 ../lib.c ../main1.c -o app) && "
                 "(cd b && $CC -std=c11 ../lib.c ../main2.c -o app)")
    rc, rep = analyze(proj, build_cmd, 'test "$(./a/app)" = "$(./b/app)"', [])
    got = verdict_map(rep)
    ctx = f"rc={rc} report={json.dumps(rep)}"
    assert got and all(f.get("build_copies") == 2 for f in rep["findings"]), ctx
    assert set(class_map(got).values()) == {"survived"}, ctx


def test_selective_tests_alone_cannot_judge_copies():
    """Copies may have to be judged by rebuilding the source, which runs --test-cmd: without one the
    run must stop instead of treating an empty command as a passing test."""
    proj = os.path.join(scratch, "selective_only")
    build_cmd = write_project(proj, [STRONG_MAIN, STRONG_MAIN])
    os.makedirs(os.path.join(proj, "tests"), exist_ok=True)
    with open(os.path.join(proj, "tests", "one.t"), "w") as f:
        f.write("x\n")
    base = [tmtc, "analyze", "--dir", proj, "--no-config", "--test-file-cmd", "./bin1 && ./bin2",
            "--test-files", "tests/*.t", "--format", "json", "--quiet"]
    res = subprocess.run(base + ["--build-cmd", build_cmd, "lib.c"], capture_output=True, text=True, timeout=300)
    rep = json.loads(res.stdout)
    assert res.returncode == 1 and rep["evaluation"] == "baseline-failed", res
    assert "several objects" in rep["error"] and "--test-cmd" in rep["error"], rep
    # With the full command given, the same run is judged (both copies run: by source rebuild)
    res = subprocess.run(base + ["--build-cmd", build_cmd, "--test-cmd", "./bin1 && ./bin2", "lib.c"],
                         capture_output=True, text=True, timeout=300)
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["summary"]["killed"] == rep["summary"]["mutants_total"] >= 4, res
    # A single executable needs no --test-cmd
    single = os.path.join(scratch, "selective_single")
    single_build = write_project(single, [STRONG_MAIN])
    os.makedirs(os.path.join(single, "tests"), exist_ok=True)
    with open(os.path.join(single, "tests", "one.t"), "w") as f:
        f.write("x\n")
    res = subprocess.run([tmtc, "analyze", "--dir", single, "--no-config", "--test-file-cmd", "./bin1",
                          "--test-files", "tests/*.t", "--format", "json", "--quiet", "--build-cmd", single_build,
                          "lib.c"], capture_output=True, text=True, timeout=300)
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["summary"]["killed"] == rep["summary"]["mutants_total"] >= 4, res


def test_variable_margin_is_not_judged_by_rebuild():
    """The variable-margin probe refuses a margin at the type's limit at run time; rewritten source
    would wrap there. When several copies run, those mutants are reported non-viable, not rebuilt."""
    main = ("int at_least(unsigned x, unsigned y);\n"
            "int main(void) { return (at_least(0, 0) == 1 && at_least(1, 2) == 0 && at_least(2, 1) == 1) ? 0 : 1; }\n")
    lib = "int at_least(unsigned x, unsigned y) {\n  return x >= y;\n}\n"
    both = os.path.join(scratch, "margin_both")
    build_cmd = write_project(both, [main, main])
    with open(os.path.join(both, "lib.c"), "w") as f:
        f.write(lib)
    rc, rep = analyze(both, build_cmd, "./bin1 && ./bin2", ["--full"])
    ctx = f"rc={rc} report={json.dumps(rep)}"
    margins = [f for f in rep["findings"] if f["rule"] == "comparison-margin"]
    assert len(margins) == 2 and all(f["verdict"] == "non-viable" for f in margins), ctx
    others = [f for f in rep["findings"] if f["rule"] != "comparison-margin"]
    assert others and all(f["verdict"] != "non-viable" for f in others), ctx
    assert all("--rule comparison-margin" in f["detail"] and "--no-test-files" in f["detail"] for f in margins), ctx
    for build, test, skipped in [
        (build_cmd, "./bin1 && ./bin2", True),
        ("$CC -std=c11 lib.c main1.c -o bin1", "./bin1", False),
    ]:
        result = subprocess.run([tmtc, "analyze", "--dir", both, "--no-config", "--build-cmd", build,
                                 "--test-cmd", test, "--no-test-files", "--rule", "comparison-margin",
                                 "--format", "json", "lib.c"], capture_output=True, text=True, timeout=300)
        findings = json.loads(result.stdout)["findings"]
        assert len(findings) == 2, result
        assert ("2 comparison-margin mutant(s) not evaluated" in result.stderr) == skipped, result
        if skipped:
            assert "one executable" in result.stderr and "--no-test-files" in result.stderr, result
        else:
            assert "comparison-margin mutant(s) not evaluated" not in result.stderr, result.stderr
            assert any(f["verdict"] == "killed" for f in findings), result
    # One reached copy: the probe judges them as before
    rc, rep = analyze(both, build_cmd, "./bin1", ["--full"])
    margins = [f for f in rep["findings"] if f["rule"] == "comparison-margin"]
    assert len(margins) == 2 and any(f["verdict"] != "non-viable" for f in margins), json.dumps(rep)


def test_shards_partition_source_mutants():
    """Every source mutant lands in exactly one shard, however many copies it has."""
    proj = os.path.join(scratch, "shards")
    build_cmd = write_project(proj, [STRONG_MAIN, WEAK_MAIN, WEAK_MAIN])
    _, full = analyze(proj, build_cmd, "./bin1", [])
    full_ids = set(verdict_map(full))
    assert len(full_ids) >= 4, full
    for count in (2, 3):
        seen = []
        for index in range(1, count + 1):
            _, rep = analyze(proj, build_cmd, "./bin1", ["--shard", f"{index}/{count}"])
            seen += list(verdict_map(rep))
        assert len(seen) == len(set(seen)), f"a source mutant is in two shards ({count}): {seen}"
        assert set(seen) == full_ids, f"shards {count} do not cover the run: {seen} vs {full_ids}"


def write_variant_project(proj, lib):
    os.makedirs(proj, exist_ok=True)
    with open(os.path.join(proj, "lib.c"), "w") as f:
        f.write(lib)
    for i, body in enumerate((STRONG_MAIN, WEAK_MAIN), 1):
        with open(os.path.join(proj, f"main{i}.c"), "w") as f:
            f.write(body)
    return "$CC -std=c11 -DVARIANT lib.c main1.c -o bin1 && $CC -std=c11 lib.c main2.c -o bin2"


def test_conditional_arms_stay_separate():
    """The same expression in #if and #else arms is two source mutants: distinct IDs, own verdicts,
    and a resumed run must not hand one arm's verdict to the other."""
    lib = ("int is_adult(int age) {\n#ifdef VARIANT\n  return age >= 18;\n#else\n"
           "  return age >= 18;\n#endif\n}\n")
    proj = os.path.join(scratch, "arms")
    build_cmd = write_variant_project(proj, lib)
    extra = ["--checkpoint", os.path.join(proj, "ckpt.tsv")]
    rc, rep = analyze(proj, build_cmd, "./bin1 && ./bin2", extra)
    ctx = f"rc={rc} report={json.dumps(rep)}"
    got = verdict_map(rep)
    by_line = {}
    for f in rep["findings"]:
        by_line.setdefault(f["line"], []).append(f["verdict"])
    assert set(by_line) == {3, 5}, ctx
    assert len(by_line[3]) == len(by_line[5]) >= 2, ctx
    assert set(by_line[3]) == {"killed"}, ctx            # strong test runs the VARIANT arm
    assert SURVIVORS & set(by_line[5]), ctx              # weak test runs the other arm
    assert all("build_copies" not in f for f in rep["findings"]), ctx
    rc2, rep2 = analyze(proj, build_cmd, "./bin1 && ./bin2", extra)
    assert rc2 == rc and verdict_map(rep2) == got, f"{ctx}\nresume={json.dumps(rep2)}"
    assert rep2["summary"]["probe_replays"] == 0, json.dumps(rep2)


def test_copies_with_different_occurrence_numbers_merge():
    """A conditional extra comparison shifts the occurrence number in one copy only; the copies of the
    later comparison are still one source mutant."""
    lib = ("int is_adult(int age) {\n#ifdef VARIANT\n  if (age >= 18) { age += 0; }\n#endif\n"
           "  return age >= 18;\n}\n")
    proj = os.path.join(scratch, "occurrence")
    build_cmd = write_variant_project(proj, lib)
    rc, rep = analyze(proj, build_cmd, "./bin1", [])
    ctx = f"rc={rc} report={json.dumps(rep)}"
    verdict_map(rep)
    by_line = {}
    for f in rep["findings"]:
        by_line.setdefault(f["line"], []).append(f)
    assert set(by_line) == {3, 5}, ctx
    assert len(by_line[3]) == len(by_line[5]), ctx
    assert all(f["build_copies"] == 2 for f in by_line[5]), ctx
    assert all("build_copies" not in f for f in by_line[3]), ctx
    assert all(f["verdict"] == "killed" for f in by_line[5]), ctx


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
    assert "link the same object" not in res.stderr, ctx
    for command, flags, reason in [
        ("./bin1 && ./bin2", [], "baseline reached multiple copies"),
        ("./bin1", ["--verify-unreached"], "--verify-unreached requires"),
    ]:
        result = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--build-cmd", build_cmd,
                                 "--test-cmd", command, "--rule", "comparison-boundary", *flags, "lib.c"], capture_output=True, text=True, timeout=300)
        assert result.returncode == 2, result.stderr
        assert f"[tmtc] source replay required for 1 mutant(s) because {reason}" in result.stderr, result.stderr
        assert "link the same object" in result.stderr, result.stderr


with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert len(rows) >= 10, f"unexpectedly small PICT table: {len(rows)}"
for idx, row in enumerate(rows, 1):
    run_row(idx, row)
test_copies_with_tests_of_different_strength()
test_cross_binary_oracle_is_not_a_kill()
test_same_binary_name_in_two_directories()
test_selective_tests_alone_cannot_judge_copies()
test_variable_margin_is_not_judged_by_rebuild()
test_shards_partition_source_mutants()
test_conditional_arms_stay_separate()
test_copies_with_different_occurrence_numbers_merge()
test_text_report_names_copies()
print(f"[cli] S16 build-copy PICT matrix ({len(rows)} cases) + cross-binary/shard/conditional/resume/text checks verified.")
