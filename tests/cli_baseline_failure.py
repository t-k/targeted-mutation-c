"""Failure logs, copy ordering, compiler advice and file-specific timeouts."""
import csv
import json
import os
from pathlib import Path
import re
import resource
import signal
import shlex
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve())


def run(root, test, *options, target="a.c", build="$CC a.c -o app", preexec_fn=None):
    return subprocess.run([binary, "analyze", "--dir", str(root), "--format", "json",
                           "--rule", "comparison-boundary", "--build-cmd", build,
                           "--test-cmd", test, *options, target],
                          timeout=25, capture_output=True, text=True, preexec_fn=preexec_fn)


with open("verification/pict/baseline_failure.tsv") as table:
    cases = list(csv.reader(table, delimiter="\t"))[1:]
for stage, stream, config in cases:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        (root / "a.c").write_text("int main(int x,char **v){return x>=3;}\n")
        (root / "a.suite").touch()
        fail = "sh fail.sh" + (" >&2" if stream == "stderr" else "")
        (root / "fail.sh").write_text("echo START; printf '%010000d' 1; echo END:14782; exit 1\n")
        early = stage == "early"
        opts = []
        if config == "toml":
            (root / "tmt.toml").write_text("clone_preflight = " + str(early).lower() + "\n")
        elif early:
            opts.append("--clone-preflight")
        test = fail
        if stage in ("early", "copy"):
            test = 'if [ "$PWD" = "' + str(root) + '" ]; then touch original; else ' + fail + '; fi'
            if not early:
                opts.append("--source-only")
        if stage in ("early", "file"):
            opts += ["--test-files", "*.suite", "--test-file-cmd",
                     ("touch original; ./app" if early else fail) + " # {file}"]
        p = run(root, test, *opts)
        assert p.returncode == (3 if stage == "copy" else 1), p
        report = json.loads(p.stdout)
        message = report.get("error") or report["findings"][0]["detail"]
        match = re.search(r"log: (/tmp/tmt-baseline-[a-zA-Z0-9]+)", message)
        assert match and "END:14782" in message and "END:14782" in p.stderr, p
        path = Path(match[1])
        data = path.read_bytes()
        path.unlink()
        assert str(path) in p.stderr and path.is_absolute(), p
        assert b"START\n" + b"0"*9999 + b"1END:14782" in data, len(data)
        if stage in ("early", "copy"):
            assert "CC=tmt-source-cc" in p.stderr and "object" in p.stderr, p
            assert (root / "original").exists() != early and "--clone-include" in p.stderr, p

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "a.h").write_text("int f(int x){return x>=3;} int g(int x){return x>=5;}\n")
    (root / "a.c").write_text('#include "a.h"\nint main(void){return f(1)+g(1);}\n')
    p = run(root, "./app", "--source-only", target="a.h",
            build="echo cc -c a.c; $CC a.c -o app")
    assert re.search(r"a.h.*dependent.*a.c", p.stderr), p

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "a.c").write_text("int main(int x,char **v){return x>=3;}\n")
    (root / "a.suite").touch()
    (root / "spin.py").write_text("""import os, signal, sys
signal.signal(signal.SIGTERM, signal.SIG_IGN)
signal.alarm(15)
assert os.getpgrp() == int(sys.argv[1])
with open("pid", "w") as pid:
    print(os.getpid(), file=pid)
while True:
    pass
""")
    cmd = ('./app && if [ -n "$TMT_MUTANT_ID" ]; then ' + shlex.quote(sys.executable)
           + ' spin.py $$ >out 2>&1 || exit 1; fi # {file}')
    p = run(root, "./app", "--test-files", "*.suite", "--test-file-cmd", cmd,
            "--timeout", "5", "--kill-grace", ".15", "--timeout-recheck", "none")
    assert json.loads(p.stdout)["findings"][0]["verdict"].lower() == "timeout", p
    pid = (root / "pid").read_text().strip()
    state = subprocess.run(["ps", "-o", "stat=", "-p", pid], text=True, capture_output=True)
    assert (state.returncode == 1 and not state.stdout.strip()) or state.stdout.strip().startswith("Z"), state

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp).resolve()
    (root / "a.c").write_text("int main(int x,char **v){return x>=3;}\n")
    p = run(root, f'test "$PWD" = "{root}" || {{ echo ran past their time limit; exit 1; }}', "--source-only")
    finding = json.loads(p.stdout)["findings"][0]
    assert finding["verdict"] == "error" and "failed" in finding["detail"], p
    Path(re.search(r"log: (\S+)", finding["detail"])[1]).unlink()
    def limit_log():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (65536, 65536))

    p = run(root, "printf '%0100000d' 1 >&2; echo SAVEME >&2; exit 1", "--source-only",
            build="true", preexec_fn=limit_log)
    assert "log: unavailable" in p.stderr and "SAVEME" in p.stderr, p
    p = run(root, "echo START; printf '%034000000d' 1; echo END; exit 1")
    message = json.loads(p.stdout)["error"]
    path = Path(re.search(r"log: (\S+)", message)[1])
    contents = path.read_bytes()
    path.unlink()
    assert b"START" in contents and b"truncated" in contents and b"END" in contents and len(contents) < 34000000
    assert "0"*300 + "1END" in message, message

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp).resolve() / "project"
    root.mkdir()
    (root.parent / "dependency").touch()
    (root / "a.c").write_text("int main(int x,char **v){return x>=1 ? 0 : 1;}\n")
    p = run(root, "test -f ../dependency && touch checked && ./app",
            "--clone-preflight", "--clone-include", "../dependency")
    assert p.returncode == 0 and (root / "checked").exists(), p
    assert json.loads(p.stdout)["summary"]["killed"] == 1, p

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "a.c").write_text("int main(int x,char **v){return x>=3;}\n")
    for name in ("a.suite", "b.suite"):
        (root / name).touch()
    cmd = """if mkdir first 2>/dev/null; then
      (for i in 1 2 3 4 5 6 7 8 9 10; do test -f next && break; sleep .1; done
       test -f next && echo late && touch alive) 2>/dev/null &
    else
      touch next
      for i in 1 2 3 4 5 6 7 8 9 10; do test -f alive && break; sleep .1; done
      test -f alive || exit 1
    fi
    ./app # {file}"""
    p = run(root, "./app", "--report-only", "--test-files", "*.suite", "--test-file-cmd", cmd)
    assert p.returncode == 0 and (root / "alive").exists(), p

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp).resolve()
    (root / "a.c").write_text("int main(int x,char **v){return x>=3;}\n")
    # Only the original test releases the fixture, after the copy check has returned.
    build = f"""$CC a.c -o app || exit 1
    if [ "$PWD" != "{root}" ]; then
      (cd "{root}" || exit 1
       i=0; while [ "$i" -lt 100 ] && [ ! -f release ]; do sleep .1; i=$((i+1)); done
       test -f release && echo late && touch survived) 2>/dev/null &
    fi"""
    test = f"""if [ "$PWD" = "{root}" ]; then
      touch release
      for i in 1 2 3 4 5 6 7 8 9 10; do test -f survived && break; sleep .1; done
      test -f survived || exit 1
    fi
    ./app"""
    p = run(root, test, "--clone-preflight", "--report-only", build=build)
    assert p.returncode == 0 and (root / "survived").exists(), p

    # A sparse file crosses the limit without allocating 65 MiB. The shell must stop before touch.
    p = run(root, """python3 -c 'import os; os.ftruncate(1, 65 << 20)'; sleep 2; touch continued""", "--report-only")
    assert p.returncode and "stdout exceeded 64 MiB" in p.stderr and not (root / "continued").exists(), p
    for path in set(re.findall(r"log: (/tmp/tmt-baseline-[a-zA-Z0-9]+)", p.stderr)):
        Path(path).unlink(missing_ok=True)
