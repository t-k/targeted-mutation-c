"""Baseline progress and incremental build guidance with redirected output."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

with open("verification/pict/setup.tsv") as matrix:
    rows = list(csv.reader(matrix, delimiter="\t"))[1:]
for mode, files, extra in rows:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "a.c").write_text("int f(int x){return x<3;}\nint g(int x){return x<5;}\n")
        (root / "main.c").write_text("int f(int),g(int); int main(void){f(1);g(1);return 0;}\n")
        (root / "other.c").write_text("int other;\n")
        (root / "a.suite").touch()
        (root / "b.suite").touch()
        pause = "printf '%s%s\\n' HIDDEN _VALUE; sleep .25; "
        # A distinct path before the common one must neither match nor stop the search.
        build = pause + "set -e; echo cc -c unique-$$.c; "
        if extra == "yes":
            build += "echo cc -c other.c -o other.o; $CC -c other.c -o other.o; "
        build += "echo cc -c a.c; $CC a.c main.c -o one; $CC a.c main.c -o two"
        test = pause + "./one && ./two"
        args = [sys.argv[1], "analyze", "--dir", tmp, "--no-config", "--format", "json",
                "--rule", "comparison-boundary", "--build-cmd", build, "--test-cmd", test,
                "--sanitizer-build-cmd", pause + "true", "--sanitizer-test-cmd", pause + "true",
                "--sanitizer-scope", "all", "-j2", "a.c"]
        if files == "multiple":
            args += ["--test-files", "*.suite", "--test-file-cmd", test + " # {file}"]
        if mode in ("explicit", "quiet"):
            args += ["--progress"]
        if mode == "quiet":
            args += ["--quiet"]
        env = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="0" if mode == "disabled" else ".05")
        p = subprocess.run(args, env=env, capture_output=True, text=True, timeout=90)
        assert p.returncode == 2 and json.loads(p.stdout)["summary"]["source_replays"] == 2, p
        assert "HIDDEN_VALUE" not in p.stderr, p.stderr
        lines = [line for line in p.stderr.splitlines() if "[tmtc] setup " in line]
        if mode in ("disabled", "quiet"):
            assert not lines, lines
        else:
            expected = {"copy-build", "copy-test", "baseline-build", "baseline-test", "sanitizer-build", "sanitizer-test"}
            if files == "multiple":
                expected.add("test-files")
                assert any("test-files 1/2" in line for line in lines), lines
            assert {line.split()[2] for line in lines} == expected, lines
            previous = {}
            for line in lines:
                stage = line.split()[2]
                elapsed = float(line.split("elapsed=")[1].removesuffix("s"))
                # Reported times are rounded to hundredths of a second.
                assert "/" in line and elapsed - previous.get(stage, 0) >= .039, lines
                previous[stage] = elapsed
        assert p.stderr.count("prebuild") == int(extra == "yes" and mode != "quiet"), p.stderr
