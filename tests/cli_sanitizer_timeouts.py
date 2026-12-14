"""The sanitizer baseline gets its own limit and measures the test used for survivor replays."""
import csv
import json
from pathlib import Path
import re
import subprocess
import sys

binary, scratch, matrix = sys.argv[1:]
with open(matrix, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
for i, row in enumerate(rows):
    root = Path(scratch) / str(i)
    root.mkdir(parents=True)
    (root / "f.c").write_text("int f(int x) { return x >= 3; }\n")
    args = [binary, "analyze", "--source-only", "--dir", str(root), "--format", "json",
            "--build-cmd", "true", "--test-cmd", "true", "--rule", "comparison-boundary",
            "--sanitizer-build-cmd", "true", "--sanitizer-test-cmd", "sleep 0.2",
            "--sanitizer-scope", "all", "f.c"]
    limit, replay, suite = (row[k] for k in ("Limit", "Replay", "Suite"))
    value = "0.05" if suite == "slow" else "2"
    if limit == "default":
        source, value = "default", "120"
    elif limit == "inherited":
        source = "--baseline-timeout"
        args += [source, value]
    elif limit == "toml":
        source = "sanitizer_baseline_timeout in tmt.toml"
        (root / "tmt.toml").write_text(f"sanitizer_baseline_timeout = {value}\n")
    else:
        source = "--sanitizer-baseline-timeout"
        if limit == "unlimited":
            value = "0"
        (root / "tmt.toml").write_text("sanitizer_baseline_timeout = 9\n")
        args += [source, value]
    if replay == "explicit":
        args += ["--timeout", "7"]
    proc = subprocess.run(args, capture_output=True, text=True, timeout=40)
    report = json.loads(proc.stdout)
    assert f"sanitizer baseline test limit: {value} s ({source})" in proc.stderr, (row, proc.stderr)
    if suite == "slow":
        assert proc.returncode == 1 and report["evaluation"] == "baseline-failed", (row, report)
        assert "--sanitizer-baseline-timeout" in report["error"], report
        assert "sanitizer survivor test limit" not in proc.stderr, proc.stderr
        continue
    assert proc.returncode == 2 and report["summary"]["sanitizer_replays"] > 0, (row, report)
    times = re.search(r"sanitizer survivor test limit: ([\d.]+) s .*baseline test ([\d.]+) s", proc.stderr)
    assert times, (row, proc.stderr)
    actual, elapsed = map(float, times.groups())
    assert elapsed >= 0.18, (row, elapsed)
    expected = 21 if replay == "explicit" else 5 + 5 * elapsed
    assert abs(actual - expected) < 0.01, (row, actual, expected)
for value in ("nan", "1z", "-1", "inf"):
    invalid = subprocess.run([binary, "list", "--no-config", "--sanitizer-baseline-timeout", value],
                             capture_output=True, text=True, timeout=10)
    assert invalid.returncode == 1 and "nonnegative seconds" in invalid.stderr, invalid.stderr
print(f"[cli] Sanitizer timeout selection ({len(rows)} cases)")
