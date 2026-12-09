#!/usr/bin/env python3
"""Repeatable target options are honoured up to their limit and refused beyond it, never dropped.

Usage: cli_limits.py <tmtc> <scratch dir>
"""
import json
import os
import subprocess
import sys

tmtc, scratch = sys.argv[1], os.path.realpath(sys.argv[2])


def run(args, cwd=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=600, cwd=cwd)


# 300 functions, one comparison each, on lines 2, 5, 8, ...
N = 300
proj = os.path.join(scratch, "many")
os.makedirs(proj)
with open(os.path.join(proj, "x.c"), "w") as f:
    for i in range(N):
        f.write(f"int f{i}(int a) {{\n  return a < {i + 1};\n}}\n")
lines = [3 * i + 2 for i in range(N)]

# Every one of 300 single-line ranges counts (the 33rd and later were dropped before)
args = [tmtc, "list", "--dir", proj, "--no-config", "--format", "json"]
for ln in lines:
    args += ["--lines", f"x.c:{ln}-{ln}"]
res = run(args + ["x.c"])
assert res.returncode == 0, res.stderr[-800:]
got = {fd["line"] for fd in json.loads(res.stdout)["findings"]}
assert got == set(lines), f"lines: {len(got)} of {N} ranges mutated"

# Beyond the limit, an error instead of a silent drop
args = [tmtc, "list", "--dir", proj, "--no-config", "--format", "json"]
for k in range(1025):
    args += ["--lines", f"x.c:{k + 1}"]
res = run(args + ["x.c"])
assert res.returncode == 1 and "too many --lines ranges (maximum 1024)" in res.stderr, res.stderr[-800:]
args = [tmtc, "list", "--dir", proj, "--no-config", "--format", "json"]
for k in range(65):
    args += ["--exclude", f"none{k}.c"]
res = run(args + ["x.c"])
assert res.returncode == 1 and "too many --exclude patterns (maximum 64)" in res.stderr, res.stderr[-800:]
with open(os.path.join(proj, "tmt.toml"), "w") as f:
    f.write("".join(f'exclude = "none{k}.c"\n' for k in range(65)))
res = run([tmtc, "list", "--dir", proj, "--format", "json", "x.c"])
assert res.returncode == 1 and "too many exclude patterns (maximum 64)" in res.stderr, res.stderr[-800:]
os.remove(os.path.join(proj, "tmt.toml"))
print("[cli] S25 --lines takes up to 1024 ranges and --exclude 64 patterns; more is an error.")

# --since: every changed hunk counts, and a diff beyond the limits is an error
git = ["git", "-c", "user.email=t@example.invalid", "-c", "user.name=t"]
for cmd in (["init", "-q"], ["add", "."], ["commit", "-qm", "init"]):
    subprocess.run(git + cmd, cwd=proj, check=True, capture_output=True)
with open(os.path.join(proj, "x.c"), "w") as f:
    for i in range(N):
        f.write(f"int f{i}(int a) {{\n  return a < {i + 2};\n}}\n")
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 0, res.stderr[-800:]
got = {fd["line"] for fd in json.loads(res.stdout)["findings"]}
assert got == set(lines), f"since: {len(got)} of {N} hunks mutated"
subprocess.run(git + ["commit", "-qam", "change"], cwd=proj, check=True, capture_output=True)
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 0 and json.loads(res.stdout)["findings"] == [], f"empty diff: {res.stdout[:600]}"
big = os.path.join(scratch, "big")
os.makedirs(big)
with open(os.path.join(big, "y.c"), "w") as f:
    f.write("".join(f"int g{i}(int a) {{ return a < {i}; }}\n\n" for i in range(1100)))
for cmd in (["init", "-q"], ["add", "."], ["commit", "-qm", "init"]):
    subprocess.run(git + cmd, cwd=big, check=True, capture_output=True)
with open(os.path.join(big, "y.c"), "w") as f:
    f.write("".join(f"int g{i}(int a) {{ return a <= {i}; }}\n\n" for i in range(1100)))
res = run([tmtc, "list", "--dir", big, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 1 and "has more changed ranges than the 1024 a run takes" in (res.stdout + res.stderr), \
    f"since overflow: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
print("[cli] S25 --since takes every changed hunk up to the limit, and refuses a larger diff.")
