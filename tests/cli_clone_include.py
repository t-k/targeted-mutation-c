"""Exercise parent-relative dependencies in both kinds of build copy."""
import csv
import json
import os
from pathlib import Path
import shlex
import signal
import time
import subprocess
import sys

binary, scratch, table = sys.argv[1:]
base = Path(scratch).resolve() / "clone-include"
build = "$CC lib.c main.c -o app"


def run(*options, test="./app", san=False, status=0, build_cmd=build, source="lib.c", probe_mode=False):
    args = [binary, "analyze", "--dir", str(project), "--format", "json",
            "--rule", "comparison-boundary", "--build-cmd", build_cmd, "--test-cmd", "true" if san else test]
    if not probe_mode:
        args.append("--source-only")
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

# The previous delimiter made both command pairs spell "true|true|grep ...".
project = base / "commands"
project.mkdir(parents=True)
(project / "lib.c").write_text("int f(int x) { return x < 5; }\n")
probe = "grep -q 'x < 5' lib.c"
ck = ["--checkpoint", str(base / "pipes.ck")]
run(*ck, build_cmd="true|true", test=probe)
result = run(*ck, build_cmd="true", test="true|" + probe, status=1)
assert "fingerprint mismatch" in result.stderr + result.stdout

with Path(table).with_name("checkpoint_inputs.tsv").open() as stream:
    inputs = list(csv.DictReader(stream, delimiter="\t"))
assert inputs
for index, row in enumerate(inputs):
    project = base / f"inputs-{index}" / "sub" / "engine"
    project.mkdir(parents=True)
    (project / "lib.c").write_text("int f(int x) { return x < 5; }\n")
    prefix = "../" if row["Depth"] == "one" else "../../"
    tools = project / prefix / "tools"
    runner = tools / "bin" / "run"
    runner.parent.mkdir(parents=True)
    runner.write_text(probe + "\n")
    runner.chmod(0o644)
    include = "tools" if row["Shape"] == "dir" else "tools/bin/run"
    change = row["Change"]
    if change == "setgid" and runner.stat().st_gid != os.getegid():
        # The scratch directory can inherit a group outside the user's groups.
        os.chown(runner, -1, os.getegid())
    checkpoint = (tools if change == "outputs" else project.parent) / "inputs.ck"
    opts = ["--clone-include", prefix + include, "--checkpoint", str(checkpoint)]
    empty = tools / "bin" / "empty"
    target = tools.parent / "external"
    probe_mode = row["Mode"] == "probe"
    if probe_mode:
        (project / "main.c").write_text("int f(int); int main(void) { return f(5); }\n")
        runner.write_text("exec ./app\n")
    if change.startswith("project_"):
        target = project / "fixtures"
        target.mkdir(mode=0o755)
        target.chmod(0o755)
        (tools / "link").symlink_to(target)
    elif change == "link_project_artifact":
        (tools / "link").symlink_to(project / "app")
    elif change == "link_project_source":
        (tools / "link").symlink_to(project / "lib.c")
    elif change == "link_output":
        target.write_text("previous report")
        (tools / "link").symlink_to(target.resolve())
        opts += ["--json-out", str(target)]
    elif change == "outputs":
        (tools / "bin/report.json").write_text("previous report")
        opts += ["--json-out", str(tools / "bin/report.json")]
        # The original baseline may see the report. The mutant copy must not.
        runner.write_text(probe + " || test -f " + prefix + "tools/bin/report.json\n")
    elif change == "dir_link_internal":
        (tools / "link").symlink_to("bin")
        (tools / "bin/back").symlink_to("..")
    elif change in ("dir_link_content", "dir_link_excluded"):
        if change == "dir_link_excluded":
            target = tools / ".git"
        target.mkdir()
        (target / "fixture").write_text("before")
        (tools / "link").symlink_to(target.resolve())
        runner.write_text(probe + " || grep -q after " + prefix + "tools/link/fixture\n")
    elif change == "excluded":
        (tools / ".claude").mkdir()  # Only its excluded child should change.
    elif change in ("empty_remove", "empty_rename", "dir_mode"):
        empty.mkdir()
        empty.chmod(0o755)
    elif change == "root_mode":
        tools.chmod(0o755)
    elif change == "link_content":
        target.write_text("before")
        (tools / "link").symlink_to(target.resolve())
    test = "sh " + prefix + "tools/bin/run"
    data = tools / "data"
    data.write_bytes(b"\x00\xff")
    campaign = dict(build_cmd=build if probe_mode else "true", test=test, probe_mode=probe_mode)
    first = run(*opts, **campaign)
    if change in ("dir_link_content", "dir_link_excluded"):
        assert json.loads(first.stdout)["summary"]["killed"] == 1
        assert not checkpoint.exists(), row
        checkpoint.write_text("untouched")
        (target / "fixture").write_text("after")
        result = run(*opts, "--checkpoint-reset-on-mismatch", build_cmd="true", test=test, status=2)
        summary = json.loads(result.stdout)["summary"]
        assert summary["killed"] == 0 and summary["source_replays"] == 1, row
        assert checkpoint.read_text() == "untouched" and "checkpoint reuse disabled" in result.stderr
        continue
    if change == "outputs":
        assert json.loads(first.stdout)["summary"]["killed"] == 1, row
    assert checkpoint.stat().st_size > 0, row
    if change == "content":
        runner.write_text("./app || true\n" if probe_mode else "true\n")
    elif change == "execute":
        runner.chmod(0o744)
    elif change in ("readonly", "setgid"):
        mode = 0o444 if change == "readonly" else 0o2644
        runner.chmod(mode)
        assert runner.stat().st_mode & 0o7777 == mode, row
    elif change == "project_empty":
        (target / "enabled").mkdir()
    elif change == "project_mode":
        target.chmod(0o700)
    elif change == "link_project_source":
        with (project / "lib.c").open("a") as source:
            source.write("/* changed */\n")
    elif change == "rename":
        data.rename(tools / "renamed")
    elif change == "empty_add":
        empty.mkdir()
    elif change == "empty_remove":
        empty.rmdir()
    elif change == "empty_rename":
        empty.rename(tools / "bin" / "renamed")
    elif change == "dir_mode":
        empty.chmod(0o775)
    elif change == "root_mode":
        tools.chmod(0o775)
    elif change == "link_content":
        target.write_text("after")
    elif change == "outputs":
        assert (tools / "bin/report.json").stat().st_size > 0
    elif change == "excluded":
        for name in (".git", ".worktree", ".tmt-c-work", ".claude/worktrees"):
            (tools / name).mkdir(parents=True)
            (tools / name / "changed").touch()
    mismatch = change not in ("none", "excluded", "outputs", "dir_link_internal", "link_output", "link_project_artifact")
    result = run(*opts, **campaign, status=int(mismatch))
    if mismatch:
        assert "fingerprint mismatch" in result.stderr + result.stdout, row
    else:
        assert json.loads(result.stdout)["summary"]["probe_replays" if probe_mode else "source_replays"] == 0, row

# A transient record supersedes any previous result. A partial scan must neither
# restore that result nor replace the checkpoint, even when reset was requested.
project = base / "resume"
project.mkdir(parents=True)
(project / "lib.c").write_text("int f(int x) { return x < 5; }\n")
tools = base / "tools"
tools.mkdir()
(tools / "run").write_text(probe + "\n")
checkpoint = base / "resume.ck"
opts = ["--clone-include", "../tools", "--checkpoint", str(checkpoint)]
for verdict in (9, 10):
    result = run(*opts, build_cmd="true", test="sh ../tools/run")
    assert json.loads(result.stdout)["summary"]["source_replays"] == 1
    saved = checkpoint.read_text().splitlines()[-1].split("\t")
    assert saved[0] == "RES" and saved[2] == "1"
    saved[2] = str(verdict)
    with checkpoint.open("a") as out:
        out.write("\t".join(saved) + "\n")
result = run(*opts, build_cmd="true", test="sh ../tools/run")
assert json.loads(result.stdout)["summary"]["source_replays"] == 1
before = checkpoint.read_bytes()
os.mkfifo(tools / "pipe")
result = run(*opts, "--checkpoint-reset-on-mismatch", build_cmd="true", test="sh ../tools/run")
assert "checkpoint reuse disabled" in result.stderr and "clone_include '../tools' cannot be fingerprinted" in result.stderr
assert json.loads(result.stdout)["summary"]["source_replays"] == 1
assert checkpoint.read_bytes() == before

# The probe fails, but a source rebuild can see the changed expression and pass.
# Audit a restored kill, then resume without auditing and require a fresh probe.
project = base / "audit"
project.mkdir()
(project / "lib.c").write_text("int f(int x) { return x < 5; }\n")
(project / "main.c").write_text("int f(int); int main(void) { return f(5); }\n")
checkpoint = base / "audit.ck"
args = [binary, "analyze", "--dir", str(project), "--format", "json", "--rule", "comparison-boundary",
        "--build-cmd", build, "--test-cmd", "./app || ! grep -q 'x < 5' lib.c", "--checkpoint", str(checkpoint)]
for audit in (False, True, False):
    extra = ["--audit", "1"] if audit else []
    result = subprocess.run([*args, *extra, "lib.c"], text=True, capture_output=True, timeout=120)
    assert result.returncode == (3 if audit else 0), (result.stderr, result.stdout)
    report = json.loads(result.stdout)
    if audit:
        assert report["findings"][0]["verdict"] == "audit-disagreement", report
        assert report["summary"]["probe_replays"] == 0, report
        assert checkpoint.read_text().splitlines()[-1].split("\t")[2] == "13"
    else:
        assert report["summary"]["probe_replays"] == report["summary"]["killed"] == 1, report

# A hard link makes the restored checkpoint readable but prevents invalidation.
alias = base / "alias.ck"
os.link(checkpoint, alias)
before = checkpoint.read_bytes()
result = subprocess.run([*args, "--audit", "1", "lib.c"], text=True, capture_output=True, timeout=120)
assert result.returncode == 1 and "could not invalidate" in result.stderr, result
assert checkpoint.read_bytes() == before
alias.unlink()

# A truncated project walk must not reuse even a previously matching fingerprint.
deep = project.joinpath(*(["d"] * 33))
deep.mkdir(parents=True)
result = subprocess.run([*args, "--checkpoint-reset-on-mismatch", "lib.c"], text=True, capture_output=True, timeout=120)
assert result.returncode == 0 and json.loads(result.stdout)["summary"]["probe_replays"] == 1, result
assert checkpoint.read_bytes() == before
deep.rmdir()

# Neither an external SIGKILL nor a shell's 128 + SIGKILL proves a kill.
for source in (False, True):
    for i, stop in enumerate(("kill -9 $$", "exit 137",
                              "{ echo 'make: *** [check] Killed' >&2; exit 2; }",
                              "{ echo 'Segmentation fault' >&2; echo 'Cannot allocate memory' >&2; exit 2; }")):
        ck = base / f"kill-{source}-{i}.ck"
        opts = args[:args.index("--test-cmd")] + ["--test-cmd", "./app || " + stop, "--checkpoint", str(ck)]
        if source:
            opts += ["--source-only"]
        if i == 1:
            opts += ["--test-error-exit", "2", "--jobs", "2"]
        for _ in range(2):
            result = subprocess.run([*opts, "lib.c"], text=True, capture_output=True, timeout=120)
            assert result.returncode == 3, result
            report = json.loads(result.stdout)
            assert report["findings"][0]["verdict"] == "error", report
            assert report["summary"]["killed"] == 0
            assert report["summary"]["source_replays" if source else "probe_replays"] > 0
            assert ck.read_text().splitlines()[-1].split("\t")[2] == "12"

# A competing campaign cannot replace the pending record during an audit.
checkpoint = base / "busy.ck"
ready = base / "auditing"
cmd = "./app || { grep -q 'x < 5' lib.c && exit 1; touch " + shlex.quote(str(ready)) + "; sleep 60; }"
busy = [*args[:args.index("--test-cmd")], "--test-cmd", cmd, "--checkpoint", str(checkpoint),
        "--allow-concurrent-runs", "--timeout", "90"]
audit = subprocess.Popen([*busy, "--audit", "1", "lib.c"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    deadline = time.monotonic() + 60
    while not ready.exists() and audit.poll() is None and time.monotonic() < deadline:
        time.sleep(0.05)
    assert ready.exists(), audit.poll()
    saved = checkpoint.read_bytes()
    assert saved.splitlines()[-1].split(b"\t")[2] == b"16"
    other = subprocess.run([*busy, "lib.c"], text=True, capture_output=True, timeout=30)
    assert other.returncode == 1 and "checkpoint" in other.stderr and "in use" in other.stderr, other
    assert checkpoint.read_bytes() == saved
finally:
    if audit.poll() is None:
        audit.send_signal(signal.SIGINT)
    out, err = audit.communicate(timeout=30)
assert audit.returncode == 130 and checkpoint.read_bytes() == saved, (out, err)
resumed = subprocess.run([*busy, "lib.c"], text=True, capture_output=True, timeout=60)
assert resumed.returncode == 0 and json.loads(resumed.stdout)["summary"]["probe_replays"] == 1, resumed

# A work directory that covers the root cannot produce a reusable empty scan.
for work in (project, project.parent):
    ck = base / "root.ck"
    result = run("--quiet", "--checkpoint", str(ck), "--work-dir", str(work), probe_mode=True)
    assert not ck.exists() and "checkpoint reuse disabled" in result.stderr and str(project) in result.stderr, result

project = base / "paths"
project.mkdir()
(project / "lib.c").write_text("int f(int x) { return x < 5; }\n")
ck = base / "paths.ck"
opts = ["--quiet", "--checkpoint", str(ck)]
report = project / "report.json"
report.symlink_to(base / "outside.json")
for name in (str(report), os.path.relpath(report)):
    for attempt in (1, 0):
        result = run(*opts, "--json-out", name, build_cmd="true", test=probe)
        assert json.loads(result.stdout)["summary"]["source_replays"] == attempt
    ck.unlink()
report.unlink()
fixture = project / "fixture"
report = base / "report-link"
for i in range(2):
    fixture.write_text(str(i))
    report.unlink(missing_ok=True)
    report.symlink_to(fixture)
    result = run(*opts, "--json-out", str(report), test=probe, status=i,
                 build_cmd="ln -sf " + shlex.quote(str(base / "outside.json")) + " " + shlex.quote(str(report)))
    if i:
        assert "fingerprint mismatch" in result.stderr + result.stdout
ck.unlink()
bad = project / ".tmt-c-work/compiles" / ("0" * 64)
bad.parent.mkdir(parents=True, exist_ok=True)
bad.touch()
result = run(*opts, build_cmd="true", test=probe)
assert not ck.exists() and str(bad) in result.stderr and result.stderr.count("checkpoint reuse disabled") == 1, result
bad.unlink()
bad = project / "broken.a"
for magic, name, size in (("arch", "x/", "4"), ("arch", "#1/4", "0"), ("thin", "//", "1"),
                          ("thin", "/8", "0"), ("thin", "/ ", "0x"), ("thin", "/ ", "")):
    bad.write_bytes(f"!<{magic}>\n{name:16}{'':32}{size:10}`\n".encode())
    result = run(*opts, build_cmd="true", test=probe)
    assert not ck.exists() and str(bad) in result.stderr and "checkpoint reuse disabled" in result.stderr, result
