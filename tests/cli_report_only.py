"""A diagnostic runs the requested baseline and reports its outcome."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1]).resolve()
matrix = Path(__file__).resolve().parents[1] / "verification/pict/report_only.tsv"
with matrix.open() as table:
    for row in csv.DictReader(table, delimiter="\t"):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "f.c").write_text("int main(int n, char **v) { return n < 1; }\n")
            (root / "one.test").touch()
            full = "echo suite >> calls; " + ("exit 1" if row["Failure"] == "suite" else "./app")
            case = "echo selected >> calls; " + ("exit 1" if row["Failure"] == "selected" else "./app")
            args = [str(binary), "analyze", "--no-config", "--report-only", "--dir", scratch,
                    "--format", "json", "--build-cmd", "$CC f.c -o app", "--test-cmd", full,
                    "--" + row["Profile"], "f.c"]
            selected = row["Selection"]
            if selected != "none":
                args += ["--test-files", "*.test" if selected == "matched" else "*.missing", "--test-file-cmd", case]
            result = subprocess.run(args, capture_output=True, text=True, timeout=45)
            report = json.loads(result.stdout)
            calls = (root / "calls").read_text().splitlines() if (root / "calls").exists() else []
            expected = {"matched": ["selected"], "missing": [], "none": ["suite"]}[selected]
            ok = bool(expected) and row["Failure"] != expected[0]
            assert calls == expected, (row, calls)
            assert result.returncode == (0 if ok else 1), (row, result)
            assert report["baseline_passed"] == ok, (row, report)
            assert report["evaluation"] == ("baseline-only" if ok else "baseline-failed"), (row, report)
            if ok:
                assert report["summary"]["incomplete"] == report["summary"]["mutants_run"] == 0
                assert report["summary"]["unevaluated"] > 0
                assert "no mutant could be judged" not in result.stderr

# A source-only diagnostic accepts a per-file command without a full suite.
# A successful shell command that produces no expected probe trace still fails diagnostics.
with tempfile.TemporaryDirectory() as scratch:
    root = Path(scratch)
    (root / "one.test").touch()
    (root / "f.c").write_text("int main(int n, char **v) { return n < 1; }\n")
    args = [str(binary), "analyze", "--no-config", "--report-only", "--dir", scratch,
            "--format", "jsonl", "--build-cmd", "$CC f.c -o app", "--test-files", "*.test", "f.c"]
    for profile, command, state, code in (("--source-only", "./app", "baseline-only", 0),
                                         ("--full", "true", "incomplete", 3)):
        result = subprocess.run(args + [profile, "--test-file-cmd", command], capture_output=True, text=True, timeout=45)
        summary = json.loads(result.stdout.splitlines()[0])
        assert result.returncode == code and summary["evaluation"] == state, (summary, result)
        assert summary["baseline_passed"] == (code == 0), summary
