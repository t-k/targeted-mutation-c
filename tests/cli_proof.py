"""Proof verdicts require a passing control and two counterexamples in fresh copies."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile

tool = str(Path(sys.argv[1]).resolve())


def analyze(root, *options):
    return subprocess.run([tool, "analyze", "--dir", str(root), "--quiet", "--format", "json",
                           "--source-only", "--rule", "comparison-boundary",
                           "--build-cmd", "true", "--test-cmd", "true", *options, "lib.c"],
                          capture_output=True, text=True)


with open("verification/pict/proof.tsv") as table:
    for config, scope, outcome in list(csv.reader(table, delimiter="\t"))[1:]:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "proj"
            root.mkdir()
            name = "n" if scope == "bound" else "x"
            source = f"int f(int a, int {name}){{return a < {name};}}\n"
            (root / "lib.c").write_text(source)
            log = Path(temp) / "runs"
            code = 10 if config == "cli" else 42
            (root / "check.sh").write_text(f"""
test ! -e seen || exit 3
touch seen
echo "$PWD" >> '{log}'
test {outcome} != baseline || exit {code}
grep -q '<=' lib.c || exit 0
case {outcome} in
  fail) exit {code} ;;
  flaky) test "$(wc -l < '{log}')" -gt 2 || exit {code} ;;
  error) exit 2 ;;
esac
exit 0
""")
            opts = ["--proof-cmd", "sh check.sh"]
            if config == "toml":
                (root / "tmt.toml").write_text('proof_cmd = "sh check.sh"\nproof_failure_exit = 42\n')
                opts = []
            run = analyze(root, *opts)
            assert (root / "lib.c").read_text() == source and not (root / "seen").exists()
            if scope == "bound" and outcome == "baseline":
                assert run.returncode == 1 and "proof" in run.stderr, run
                continue
            killed = scope == "bound" and outcome == "fail"
            assert run.returncode == (0 if killed else 2), run
            report = json.loads(run.stdout)
            summary = report["summary"]
            assert summary["proof_kills"] == summary["killed"] == int(killed), run
            assert summary["proof_replays"] == int(scope == "bound"), run
            assert summary["proof_inconclusive"] == int(scope == "bound" and outcome in ("error", "flaky")), run
            assert (report["findings"][0]["evidence"] == "proof") == killed, run
            paths = log.read_text().splitlines() if log.exists() else []
            assert len(paths) == len(set(paths)) == (0 if scope == "other" else 2 + (outcome in ("fail", "flaky"))), run

with tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    (root / "lib.c").write_text("int f(int i,int n){return i < n;}\n")
    for value in ("0", "126", "127", "128", "1x"):
        assert analyze(root, "--proof-failure-exit", value).returncode == 1
    opts = ["--proof-cmd", "grep -q '<=' lib.c && exit 9 || exit 0", "--proof-failure-exit", "9"]
    assert analyze(root, *opts, "--report-only").returncode == 0
    ck = ["--checkpoint", str(root.parent / (root.name + ".ck"))]
    try:
        first = analyze(root, *opts, *ck, "--sanitizer-build-cmd", "true")
        assert first.returncode == 0 and json.loads(first.stdout)["summary"]["sanitizer_replays"] == 1, first
        again = analyze(root, "--proof-cmd", "true", *ck, "--sanitizer-build-cmd", "true")
        assert again.returncode == 2, again
    finally:
        Path(ck[1]).unlink(missing_ok=True)
    for action in ("kill -TERM $$", "sleep 5"):
        run = analyze(root, "--proof-cmd", "grep -q '<=' lib.c || exit 0; " + action,
                      "--build-timeout", "1", "--timeout-as-killed")
        assert run.returncode == 2 and json.loads(run.stdout)["summary"]["proof_inconclusive"] == 1, run
    failed = analyze(root, "--proof-cmd", "exit 10", "--write-baseline", str(root / "out.json"))
    assert failed.returncode == 1 and not (root / "out.json").exists(), failed
    (root / "main.c").write_text("int f(int,int); int main(void){return !f(1,2);}\n")
    probe = subprocess.run([tool, "analyze", "--dir", temp, "--quiet", "--format", "json",
                            "--rule", "comparison-boundary", "--build-cmd", "$CC lib.c main.c -o app",
                            "--test-cmd", "./app", *opts, "lib.c"], capture_output=True, text=True)
    assert probe.returncode == 0 and json.loads(probe.stdout)["summary"]["proof_kills"] == 1, probe
    assert analyze(root, *opts, "--require-reached").returncode == 1
    (root / "stamp").touch()
    stale = analyze(root, "--proof-cmd", "test stamp -nt lib.c || exit 10")
    assert stale.returncode == 1 and "proof" in stale.stderr, stale
