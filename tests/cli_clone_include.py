"""Exercise parent-relative dependencies in both kinds of build copy."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys

binary, scratch, table = sys.argv[1:]
base = Path(scratch).resolve() / "clone-include"
build = "$CC lib.c main.c -o app"


def run(*options, test="./app", san=False, status=0, build_cmd=build, source="lib.c"):
    args = [binary, "analyze", "--dir", str(project), "--source-only", "--format", "json",
            "--rule", "comparison-boundary", "--build-cmd", build_cmd, "--test-cmd", "true" if san else test]
    if san:
        args += ["--sanitizer-build-cmd", build, "--sanitizer-test-cmd", test, "--sanitizer-scope", "all"]
    result = subprocess.run([*args, *options, source], text=True, capture_output=True, timeout=120)
    assert result.returncode == status, (project, options, result.returncode, result.stderr, result.stdout[:1000])
    return result


with open(table) as stream:
    rows = list(csv.DictReader(stream, delimiter="\t"))
assert rows
for index, row in enumerate(rows):
    project = base / str(index) / "sub" / "engine"
    project.mkdir(parents=True)
    (project / "lib.c").write_text("int ge(int x) { return x >= 5; }\n")
    (project / "main.c").write_text("int ge(int); int main(void) { return ge(4) || !ge(5) || !ge(6); }\n")
    prefix = "../" if row["Depth"] == "one" else "../../"
    runner = prefix + "ext/sub/run"
    path = project / runner
    path.parent.mkdir(parents=True)
    path.write_text("exec ./app\n")
    include = prefix + {"dir": "ext", "nested_dir": "ext/sub", "file": "ext/sub/run",
                        "dotted": "./ext//sub/."}[row["Shape"]]
    test = "sh " + runner
    san = row["ReplayMode"] == "sanitizer_replay"
    opts = ["--quiet"] if row["Notice"] == "quiet" else []
    missing = run(*opts, test=test, san=san, status=1 if san else 3)
    expected = "sanitizer_build_cmd" if san else "build copy"
    assert expected in missing.stderr + missing.stdout, missing.stderr
    if san:
        assert "--clone-include" in missing.stderr + missing.stdout
    if row["Source"] in ("toml", "both"):
        (project / "tmt.toml").write_text(f'clone_include = "{include}"\n')
    if row["Source"] in ("cli", "both"):
        opts += ["--clone-include", str(Path(include))]
    result = run(*opts, test=test, san=san)
    stats = json.loads(result.stdout)["summary"]
    assert stats["sanitizer_kills" if san else "killed"] == stats["mutants_total"] > 0, stats
    notice = "checking build copy before "
    if row["Notice"] == "quiet":
        assert notice not in result.stderr + missing.stderr
    else:
        phase = "sanitizer" if san else "source"
        line = f"{notice}{phase} replay: test_cmd='{test}' (copy: project"
        assert line + " only)" in missing.stderr, missing.stderr
        assert line + f"; includes: {Path(include)})" in result.stderr, result.stderr

(project / "tmt.toml").unlink(missing_ok=True)
ext = project.parent / "ext"
(ext / "sub").mkdir(parents=True, exist_ok=True)
(ext / "sub/run").write_text("exec ./app\n")
for name in (".git", ".worktree"):
    (ext / name).mkdir()
(project.parent / "link").symlink_to(ext)
result = run("--clone-include=../missing", build_cmd="touch build-started; " + build,
             test="touch test-started; ./app", status=1)
assert "does not exist" in result.stderr + result.stdout
assert not (project / "build-started").exists() and not (project / "test-started").exists()
for name, reason in [("", "empty"), ("../x\t", "control"), ("/tmp/x", "relative"),
                     ("tools/x", "outside"), ("..", "specific"), ("../..", "specific"),
                     ("../a/../b", "leading"), ("../missing", "does not exist"),
                     ("../link/sub", "symlink"), ("../link", "symlink"), ("../engine", "overlap"), ("../"*60+"x", "depth")]:
    result = run("--clone-include", name, status=1)
    assert reason in result.stderr + result.stdout, (name, result.stderr, result.stdout[:500])
many = [f"--clone-include=../ext/{i}" for i in range(17)]
result = run(*many, status=1)
assert "maximum 16" in result.stderr
test = "test ! -e ../ext/.git && test ! -e ../ext/.worktree && sh ../ext/sub/run"
result = run("--clone-include=../ext/sub", "--clone-include=../ext", "--clone-exclude", "unused", test=test)
assert "excludes: unused" in result.stderr
run("--clone-include=../ext/sub", test="sh ../ext/sub/run && test -d ../ext/.git", status=1)
ck = ["--checkpoint", str(base / "ck")]
run(*ck, "--clone-include=../ext")
result = run(*ck, "--clone-include=../ext/sub", status=1)
assert "fingerprint mismatch" in result.stderr + result.stdout

(ext / ".worktree/tool").write_text("exec ./app\n")
includes = ["--clone-include=../ext", "--clone-include=../ext/.worktree/tool"]
for order in (includes, includes[::-1]):
    run(*order, test="sh ../ext/.worktree/tool")
for command in ("echo ready && ./app", "printf ready; ./app"):
    result = run(test=command)
    assert f"before source replay: test_cmd='{command}' (copy: project only)" in result.stderr

(project / "lib.c").write_text("int f(int a, int n){return a < n;}\n")
(ext / "proof").write_text("grep -q '<=' lib.c && exit 10 || exit 0\n")
result = run("--clone-include=../ext/proof", "--proof-cmd", "sh ../ext/proof", build_cmd="true", test="true")
assert json.loads(result.stdout)["summary"]["proof_kills"] == 1, result.stdout


project = base / "deep" / "sub" / "engine"
project.mkdir(parents=True)
(project.parent.parent / "shared").mkdir()
(project.parent / "out").mkdir()
(project / "a.c").write_text("int ge(int x) { return x >= 5; }\n")
(project / "main.c").write_text("int ge(int); int main(void) { return !ge(5); }\n")
result = run("--clone-include", "../../shared", source="a.c",
             build_cmd="$CC -c a.c -o ../out/a.o && $CC ../out/a.o main.c -o app")
stats = json.loads(result.stdout)["summary"]
assert stats["killed"] == stats["mutants_total"] > 0, stats

runner = project.parent / "ext_runner.sh"
runner.write_text("#!/bin/sh\nexec ./app\n")
runner.chmod(0o755)
os.utime(runner, (1577836800, 1577836800))
result = run("--clone-include", "../ext_runner.sh", source="a.c", build_cmd="$CC a.c main.c -o app",
             test="python3 -c 'import os, stat; s = os.stat(\"../ext_runner.sh\"); "
                  "assert stat.S_IMODE(s.st_mode) == 0o755 and s.st_mtime_ns == 1577836800000000000' "
                  '&& ../ext_runner.sh')
stats = json.loads(result.stdout)["summary"]
assert stats["killed"] == stats["mutants_total"] > 0, stats
