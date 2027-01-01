"""Failure logs, copy ordering, compiler advice and file-specific timeouts."""
import csv
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve())


def run(root, test, *options, target="a.c", build="$CC a.c -o app"):
    return subprocess.run([binary, "analyze", "--dir", str(root), "--format", "json",
                           "--rule", "comparison-boundary", "--build-cmd", build,
                           "--test-cmd", test, *options, target],
                          timeout=25, capture_output=True, text=True)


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
    try:
        os.kill(int((root / "pid").read_text()), 0)
    except ProcessLookupError:
        pass
    else:
        raise AssertionError("loop survived timeout")

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp).resolve() / "project"
    root.mkdir()
    (root.parent / "dependency").touch()
    (root / "a.c").write_text("int main(int x,char **v){return x>=1 ? 0 : 1;}\n")
    p = run(root, "test -f ../dependency && touch checked && ./app",
            "--clone-preflight", "--clone-include", "../dependency")
    assert p.returncode == 0 and (root / "checked").exists(), p
    assert json.loads(p.stdout)["summary"]["killed"] == 1, p
