"""Target selection, per-file suites and prior kills."""
import csv
import json
from pathlib import Path
import subprocess
import sys

exe, scratch, table = sys.argv[1:]
repo = Path(scratch) / "repo"
subprocess.run(["git", "clone", "--quiet", "--no-checkout", "--shared", str(Path(__file__).resolve().parents[1]), repo], check=True)
root = repo / "fixture"
root.mkdir()


def run(mode, *args):
    p = subprocess.run([exe, mode, "--format", "json", *args], cwd=root, text=True, capture_output=True, timeout=60)
    assert p.stdout, p.stderr
    return json.loads(p.stdout), p.stderr, p.returncode


for i, row in enumerate(csv.DictReader(open(table), delimiter="\t")):
    name = f"f{i}.{row['Ext']}"
    (root / name).write_text("int f(int x){return x >= 1;}\n")
    if row["Git"] == "diff":
        subprocess.run(["git", "add", name], cwd=root, check=True)
    args = [name]
    if row["Target"] == "config":
        (root / "tmt.toml").write_text(f'include = "{name}"\n')
        args = []
    if row["Target"] == "excluded":
        args += ["--exclude", name]
    data, err, rc = run("list", "--since", "HEAD", *args)
    assert rc == 0, err
    if row["Target"] == "excluded":
        assert "exclude" in err and name in str(data["scan"]["diagnostics"]), (data, err)
    else:
        assert data["scan"]["files_scanned"] == 1 and data["findings"], (row, data)
    (root / "tmt.toml").unlink(missing_ok=True)

for args in [["missing.inc"], ["--since", "HEAD", "missing.h"], ["--since", "HEAD", "absent*.c"],
             ["--since", "HEAD", "--exclude", "f0.inc", "f0.inc"]]:
    data, err, rc = run("analyze", "--build-cmd", "touch built", "--test-cmd", "false", *args)
    assert not (root / "built").exists() and str(root.resolve()) in err and args[-1] in err, err
    notes = str(data["scan"]["diagnostics"])
    assert args[-1] in notes, data
    if "--since" in args:
        assert "f1.inc" in notes and "outside include" in notes, notes
    if "--exclude" in args:
        assert "matched exclude" in notes, notes

(root / "clean.h").touch()
subprocess.run(["git", "add", "clean.h"], cwd=root, check=True)
for flags, expected in [([], 0), (["--fail-on-empty"], 1), (["--require-reached"], 1)]:
    data, err, rc = run("analyze", "--build-cmd", "touch built", "--test-cmd", "false",
                        "--since", "HEAD", *flags, "clean.h")
    assert not (root / "built").exists() and rc == expected, (rc, err)

src = root / "a.c"
src.write_text("int f(int x){return x >= 1;}\nint main(void){return !f(1);}\n")
for name in ["a.suite", "b.suite"]:
    (root / name).touch()
base = ["--build-cmd", "$CC a.c -o app", "--lines", "a.c:1", "a.c"]
_, err, rc = run("analyze", *base, "--report-only", "--test-file-cmd", "echo {file} >> ran && ./app",
                 "--test-files", "a.suite", "--test-files", "b.suite", "--test-files", "a.suite")
assert rc == 0 and sorted((root / "ran").read_text().splitlines()) == ["a.suite", "b.suite"], err
assert any("2" in line and "a.suite" in line and "b.suite" in line for line in err.splitlines()), err
base += ["--test-cmd", "./app", "--source-only", "-j", "1"]
first, err, rc = run("analyze", *base)
kills = [m for m in first["findings"] if m["verdict"] == "killed"]
assert kills, (first, err)
base += ["--skip-killed-from", "prior.json"]
for change in ["none", "replacement", "source"]:
    if change == "replacement":
        for m in kills:
            m["replacement"] += "!"
    if change == "source":
        for m in kills:
            m["replacement"] = m["replacement"][:-1]
        src.write_text(src.read_text() + "/* new */\n")
    (root / "prior.json").write_text(json.dumps(first))
    data, err, rc = run("analyze", *base)
    assert data["summary"]["killed"] == len(kills), (data, err)
    reused = [m for m in data["findings"] if m["evidence"] == "prior-report"]
    assert len(reused) == (len(kills) if change == "none" else 0), (data, err)
    assert data["summary"]["source_replays"] == first["summary"]["source_replays"] - len(reused), data
