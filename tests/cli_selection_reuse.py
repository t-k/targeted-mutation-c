"""Target selection, per-file suites and prior kills."""
import csv
import hashlib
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

for args in [ ["--since", "HEAD", "missing.h"], ["--since", "HEAD", "absent*.c"],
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

data, err, rc = run("analyze", "--since", "HEAD", "--candidate", "deadbeefdeadbeef",
                    "--build-cmd", "touch built", "--test-cmd", "false", "clean.h")
assert rc == 3 and data["evaluation"] == "incomplete" and not (root / "built").exists(), (data, err)

for target in ["gen.c", "gen*.c"]:
    data, err, rc = run("analyze", "--include", target, "--include", "absent/*.c",
                        "--build-cmd", "echo 'int main(int x,char **v){return x>=3;}' >gen.c && $CC gen.c -o app",
                        "--test-cmd", "./app", "--report-only")
    assert rc == 0 and data["findings"] and "absent/*.c" in err, (data, err)
    assert not any(target in line for line in err.splitlines() if "not scanned" in line), err
    (root / "gen.c").unlink()
data, err, rc = run("analyze", "--build-cmd", "touch built", "--test-cmd", "touch tested", "missing.inc")
assert rc == 1 and (root / "built").exists() and not (root / "tested").exists() and "missing.inc" in err, err
data, err, rc = run("list", "--quiet", "f0.inc", "absent/*.c")
assert "not scanned" not in err and "absent/*.c" in str(data["scan"]["diagnostics"]), (data, err)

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
for change in ["none", "timeout-killed", "proof", "replacement", "source"]:
    for m in kills:
        m["evidence"] = change if change in ("timeout-killed", "proof") else "source-replay"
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

# The baseline rewrites the input after the build. Only the frozen copy is replayed.
src.write_text("int f(int x){return x >= 1;}\nint main(void){return !f(1);}\n")
probe = ["--build-cmd", "$CC a.c -o app", "--lines", "a.c:1", "--rule", "comparison-boundary", "a.c"]
expected = src.read_bytes() + b"/* regenerated */\n"
updated, err, rc = run("analyze", *probe, "--source-only", "--test-cmd",
                       f'if [ "$PWD" = "{root.resolve()}" ]; then grep -q regenerated a.c || echo "/* regenerated */" >> a.c; fi; ./app')
assert src.read_bytes() == expected
assert updated["findings"][0]["source_sha256"] == hashlib.sha256(expected).hexdigest(), (updated, err)
assert updated["findings"][0]["verdict"] == "killed", (updated, err)

# A reused kill has no current probe execution for the audit to compare.
prior, err, rc = run("analyze", *probe, "--test-cmd", "./app")
assert prior["findings"][0]["verdict"] == "killed", (prior, err)
(root / "prior.json").write_text(json.dumps(prior))
data, err, rc = run("analyze", *probe, "--test-cmd", "./app || true", "--audit", "1",
                    "--skip-killed-from", "prior.json")
assert data["findings"][0]["evidence"] == "prior-report" and "audit disagreement" not in err, (data, err)

# x >= 2 is equivalent to the prior x > 1, but the current suite accepts it.
data, err, rc = run("analyze", "--build-cmd", "$CC a.c -o app", "--lines", "a.c:1", "a.c",
                    "--test-cmd", "./app || true", "--deterministic", "--checkpoint", "checkpoint",
                    "--skip-killed-from", "prior.json")
by_text = {m["replacement"]: m for m in data["findings"]}
assert by_text["x > 1"]["evidence"] == "prior-report", (data, err)
assert by_text["x >= 2"]["verdict"] == "assertion-gap", (data, err)

for i in range(14):
    (root / f"extra{i}.c").write_text("int x;\n")
data, err, rc = run("list", "--since", "HEAD", "a.c")
assert "more not scanned" in err and len(data["scan"]["diagnostics"]) >= 14, (data, err)

for raw in ('{"evaluation":"complete","summary":{"mutants_total":1},"findings":[]}', None, "{", '{"findings":[]}', '{"evaluation":"interrupted","findings":[]}'):
    if raw is not None:
        (root / "bad.json").write_text(raw)
    data, err, rc = run("analyze", "--build-cmd", "touch unexpected; $CC a.c -o app",
                        "--test-cmd", "./app", "--skip-killed-from", "bad.json", "a.c")
    assert rc == 1 and "--skip-killed-from" in str(data) and not (root / "unexpected").exists(), (data, err)

full = [*probe[:4], "a.c", "--deterministic", "-j", "1"]
inherited, err, rc = run("analyze", *full, "--test-cmd", "./app")
by_text = {m["replacement"]: m for m in inherited["findings"]}
assert by_text["x >= 2"]["evidence"] == "observed" and by_text["x >= 2"]["verdict"] == "killed", (inherited, err)
(root / "both.json").write_text(json.dumps(inherited))
# Match the report validated before the build even if the build replaces it.
data, err, rc = run("analyze", "--build-cmd", "echo '{}' > both.json; $CC a.c -o app", *full[2:],
                    "--test-cmd", "./app || true", "--skip-killed-from", "both.json")
by_text = {m["replacement"]: m for m in data["findings"]}
assert by_text["x > 1"]["evidence"] == "prior-report" and by_text["x >= 2"]["verdict"] == "assertion-gap", (data, err)

data, err, rc = run("analyze", *probe, "--source-only", "--test-cmd", "true", "--require-reached",
                    "--skip-killed-from", "prior.json")
assert rc == 1 and data["findings"][0]["evidence"] == "prior-report", (data, err)

before = src.read_bytes()
data, err, rc = run("analyze", "--build-cmd", "$CC a.c -o app && echo '/* later */' >> a.c",
                    *probe[2:], "--test-cmd", "./app")
assert data["findings"][0]["source_sha256"] == hashlib.sha256(before).hexdigest(), (data, err)
(root / "changed.json").write_text(json.dumps(data))
data, err, rc = run("analyze", *probe, "--test-cmd", "./app || true", "--skip-killed-from", "changed.json")
assert data["findings"][0]["verdict"] == "assertion-gap", (data, err)

for path, target, cleanup in [("gen.c", "gen.c", "rm gen.c"),
                              ("node_modules/gen.c", "node_modules/*.c", "true")]:
    build = f"mkdir -p node_modules && cp a.c {path} && $CC {path} -o app && {cleanup}"
    data, err, rc = run("analyze", "--build-cmd", build, "--test-cmd", "./app",
                        "--rule", "comparison-boundary", target)
    assert rc == 0 and any(m["file"] == path and m["verdict"] == "killed" and
                           m["source_sha256"] == hashlib.sha256(src.read_bytes()).hexdigest()
                           for m in data["findings"]), (data, err)

build = "cp a.c gen.c && echo 'extern int raise(int); void unused(void){raise(1);}' >> gen.c && $CC gen.c -o app && rm gen.c"
data, err, rc = run("analyze", "--build-cmd", build, "--test-cmd", "./app",
                    "--rule", "comparison-boundary", "gen.c")
assert rc == 1 and "raise()" in err, (data, err)

partial = root / "partial.inc"
partial.write_text('int partial(int x){return x >= 2;}\n#include "missing-dependency.h"\n')
args = ["--since", "HEAD", "--build-cmd", "$CC a.c -o app", "--test-cmd", "./app", "--report-only"]
data, err, rc = run("analyze", *args)
assert rc == 0 and any(m["file"] == partial.name for m in data["findings"]), (data, err)
data, err, rc = run("analyze", *args, "--fail-on-parse-error")
assert rc == 1 and data["scan"]["parse_errors"] > 0, (data, err)
partial.unlink()

for name in ("unused.hpp", "foreign.inc"):
    (root / name).write_text("this is not C!\n")
for flags in ([], ["--source-only"]):
    args = ["--since", "HEAD", "--build-cmd", "$CC a.c -o app", "--test-cmd", "./app", "--report-only", *flags]
    data, err, rc = run("analyze", *args)
    assert rc == 0 and any(m["file"] == "a.c" for m in data["findings"]), (data, err)
    assert "foreign.inc" in err and "unused.hpp" in err, err
    data, err, rc = run("analyze", *args, "--fail-on-parse-error")
    assert rc == 1 and data["scan"]["parse_errors"] > 0, (data, err)
    data, err, rc = run("analyze", *args, "foreign.inc")
    assert rc == 1 and data["evaluation"] == "baseline-failed", (data, err)

(root / "tmt.toml").write_text('test_files = "' + "x"*512 + '"\n')
p = subprocess.run([exe, "list", "a.c"], cwd=root, text=True, capture_output=True)
assert p.returncode and "test_files" in p.stderr, p
