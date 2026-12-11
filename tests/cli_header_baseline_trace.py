"""A passing baseline only needs a runtime trace when it will judge probe mutants."""
import csv
import json
from pathlib import Path
import subprocess
import sys

tmtc, scratch, matrix = sys.argv[1:]
with open(matrix, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))

for index, row in enumerate(rows):
    project = Path(scratch) / f"header-baseline-{index}"
    project.mkdir()
    (project / "limit.h").write_text("static inline int fits(int x) {\n  return x < 3;\n}\n")
    (project / "app.c").write_text(
        '#include "limit.h"\n'
        'static int positive(int x) {\n  return x > 0;\n}\n'
        'int main(void) {\n'
        '  return fits(2) && !fits(3) && positive(1) && !positive(0) ? 0 : 1;\n'
        '}\n'
    )
    (project / "suite.txt").touch()
    mixed = row["Target"] == "mixed"
    split = row["Tests"] == "split"
    baseline = row["Baseline"]
    test = {"no_trace": "true", "fail": "false"}.get(baseline, "./app")
    # A header-only build of app has no instrumented translation unit.
    full_test = test if not split and (mixed or baseline == "fail") else "./app"
    if baseline == "full_fail":
        full_test = "false"
    targets = ["--lines", "limit.h:2-2", "limit.h"]
    if mixed:
        targets += ["--lines", "app.c:3-3", "app.c"]
    cmd = [tmtc, "analyze", "--dir", str(project), "--no-config", "--quiet",
           "--format", "json", "--build-cmd", "$CC -std=c11 app.c -o app",
           "--test-cmd", full_test, *targets]
    if split:
        cmd += ["--test-files", "suite.txt", "--test-file-cmd", test]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    report = json.loads(res.stdout)
    summary = report["summary"]
    context = (row, res.returncode, res.stderr, report)
    if baseline == "fail":
        assert res.returncode == 1 and report["evaluation"] == "baseline-failed", context
        assert ("baseline test file" if split else "baseline test suite") in report["error"], context
    elif baseline == "full_fail":
        assert res.returncode == 1 and report["evaluation"] == "baseline-failed", context
        assert "baseline --test-cmd failed" in report["error"], context
    elif mixed and baseline == "no_trace":
        assert res.returncode == 3 and "baseline trace incomplete" in res.stderr, context
    else:
        assert res.returncode in (0, 2) and report["evaluation"] == "complete", context
        assert summary["incomplete"] == 0 and summary["killed"] > 0, context
        assert summary["source_replays"] > 0 and (summary["probe_replays"] > 0) == mixed, context

print(f"[cli] PICT header baseline trace: {len(rows)}/{len(rows)} rows verified.")
