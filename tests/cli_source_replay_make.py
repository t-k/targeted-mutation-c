#!/usr/bin/env python3
"""Source replay with a timestamp-driven build tool.

Each mutant is evaluated in a clone of the project that still holds the baseline build's outputs.
A build tool that compares modification times in whole seconds (GNU make 3.81, the macOS default)
skips the rebuild when the mutated source is written within the second the baseline build ended,
and the stale binary then "survives" every mutant.

Usage: cli_source_replay_make.py <tmtc> <scratch dir>
"""
import json
import os
import subprocess
import sys

tmtc, scratch = sys.argv[1], sys.argv[2]

LIB = "int is_adult(int age) {\n  return age >= 18;\n}\n"
MAIN = (
    "int is_adult(int age);\n"
    "int main(void) { return (is_adult(17) == 0 && is_adult(18) == 1 && is_adult(19) == 1) ? 0 : 1; }\n"
)
MAKEFILE = "app: lib.c main.c\n\t$(CC) -std=c11 lib.c main.c -o app\n"

for attempt in range(1, 4):
    proj = os.path.join(scratch, f"make{attempt}")
    os.makedirs(proj)
    for name, body in (("lib.c", LIB), ("main.c", MAIN), ("Makefile", MAKEFILE)):
        with open(os.path.join(proj, name), "w") as f:
            f.write(body)
    res = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--source-only", "--build-cmd", "make",
                          "--test-cmd", "./app", "--format", "json", "--quiet", "lib.c"],
                         capture_output=True, text=True, timeout=300)
    rep = json.loads(res.stdout)
    ctx = f"attempt {attempt}: rc={res.returncode} stderr={res.stderr} report={json.dumps(rep)}"
    assert rep["summary"]["mutants_total"] >= 4, ctx
    assert rep["summary"]["source_replays"] == rep["summary"]["mutants_total"], ctx
    assert rep["summary"]["killed"] == rep["summary"]["mutants_total"], ctx
    assert res.returncode == 0, ctx
print("[cli] S17 source replay rebuilds under a timestamp-driven build tool (3 runs).")
