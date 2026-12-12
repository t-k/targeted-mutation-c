"""A warm baseline cannot bound the time to recompile a changed source or header."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

tmtc, table = sys.argv[1:]


def run(root, row):
    target = "lib.h" if row["Target"] == "header" else "lib.c"
    (root / target).write_text("int hit(int x) { return x >= 5; }\n")
    prefix = '#include "lib.h"\n' if target == "lib.h" else "int hit(int);\n"
    (root / "main.c").write_text(prefix + "int main(void) { return !hit(5) || hit(4); }\n")
    build = "case $PWD in */iso-*) sleep 0.15;; esac; $CC main.c " + ("lib.c " if target == "lib.c" else "") + "-o app"
    cmd = [tmtc, "analyze", "--dir", str(root), "--no-config", "--format", "json", "-j", row["Jobs"],
           "--build-cmd", build, "--test-cmd", "./app", target]
    if target == "lib.c":
        cmd.append("--source-only")
    if row["Progress"] == "quiet":
        cmd.append("--quiet")
    env = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="0" if row["Progress"] == "disabled" else "0.04")
    result = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=120)
    ctx = row, result.stderr, result.stdout
    assert result.returncode == 0 and json.loads(result.stdout)["summary"]["source_replays"] >= 3, ctx
    assert "upper estimate" not in result.stderr, ctx
    lines = [line for line in result.stderr.splitlines() if "[tmtc] progress:" in line]
    if row["Progress"] != "normal":
        assert not lines, ctx
        return
    assert "baseline may be incremental" in result.stderr, ctx
    assert any("source ETA ~" in line and "build=" in line and "test=" in line for line in lines), ctx
    assert not any("source ETA" in line for line in lines if "progress: 0/" in line), ctx
    assert "100.0%" in lines[-1] and "source ETA" not in lines[-1], ctx


with open(table) as cases:
    for case in csv.DictReader(cases, delimiter="\t"):
        with tempfile.TemporaryDirectory() as tmp:
            run(Path(tmp), case)

with tempfile.TemporaryDirectory() as tmp:
    (Path(tmp) / "x.c").write_text("int main(int argc, char **argv) { return argc >= 2; }\n")
    cmd = [tmtc, "analyze", "--dir", tmp, "--no-config", "--format", "json", "--source-only",
           "--rule", "comparison-boundary", "--timeout", "1", "--build-cmd", "$CC x.c -o app",
           "--test-cmd", 'case $PWD in */iso-*) sleep 20;; esac; ./app', "x.c"]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    findings = json.loads(res.stdout)["findings"]
    assert len(findings) == 1 and findings[0]["verdict"] == "timeout", res
    detail = findings[0]["detail"]
    assert "tests ran past their time limit of 5 s" in detail and "--timeout" in detail, res
print("[cli] Measured source replay ETA and test timeout verified.")
