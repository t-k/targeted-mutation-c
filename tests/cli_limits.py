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
# The same through an instrumented build (tmt-cc): every range, and include and exclude patterns past
# 4 KB of text, reach the compiler wrapper (it read 32 ranges and a 4 KB pattern list before)
with open(os.path.join(proj, "z.c"), "w") as f:
    f.write("int z(int a) {\n  return a > 7;\n}\n")
with open(os.path.join(proj, "main.c"), "w") as f:
    f.write("int main(void) { return 0; }\n")
pad = "d" * 200
args = [tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--timeout-as-killed",
        "--build-cmd", "$CC -c x.c -o x.o && $CC -c z.c -o z.o && $CC -c main.c -o main.o && $CC x.o z.o main.o -o app",
        "--test-cmd", "./app"]
for ln in lines:
    args += ["--lines", f"x.c:{ln}-{ln}"]
args += ["--lines", "z.c:1-3"]
for k in range(25):
    args += ["--exclude", f"{pad}{k}/*.c"]
args += ["--exclude", "z.c"]
res = run(args + [f"{pad}{k}/a.c" for k in range(25)] + ["x.c", "z.c"])
rep = json.loads(res.stdout) if res.stdout.startswith("{") else None
assert rep is not None and rep["summary"]["incomplete"] == 0, f"rc={res.returncode} {res.stderr[-800:]} {res.stdout[:400]}"
got = {(fd["file"], fd["line"]) for fd in rep["findings"]}
assert {ln for (fl, ln) in got if fl == "x.c"} == set(lines), f"instrumented: {len({1 for (fl, _) in got if fl == 'x.c'})} of {N} ranges"
assert not any(fl == "z.c" for (fl, _) in got), f"instrumented: an exclude past 4 KB was dropped: {sorted(got)[:5]}"
for name in ("z.c", "main.c"):
    os.remove(os.path.join(proj, name))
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
# A clean tree with a target path, and a change that only deletes lines: nothing to mutate (the
# whole file was scanned before, with no range to hold it to)
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD", "x.c"])
assert res.returncode == 0 and json.loads(res.stdout)["findings"] == [], f"empty diff, x.c: {res.stdout[:600]}"
with open(os.path.join(proj, "x.c")) as f:
    body = f.read()
with open(os.path.join(proj, "x.c"), "w") as f:
    f.write(body.replace("int f0(int a) {\n  return a < 2;\n}\n", ""))
for extra in ([], ["x.c"]):
    res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"] + extra)
    assert res.returncode == 0 and json.loads(res.stdout)["findings"] == [], f"deletion only {extra}: {res.stdout[:600]}"
# diff.noprefix in the user's Git configuration does not hide a change
with open(os.path.join(proj, "x.c"), "w") as f:
    f.write(body.replace("return a < 2;", "return a <= 2;"))
subprocess.run(["git", "config", "diff.noprefix", "true"], cwd=proj, check=True)
res = run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--since", "HEAD"])
assert res.returncode == 0 and {fd["line"] for fd in json.loads(res.stdout)["findings"]} == {2}, \
    f"noprefix: {res.stdout[:600]} {res.stderr[-400:]}"
subprocess.run(["git", "checkout", "-q", "--", "x.c"], cwd=proj, check=True)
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
# With a target path, the changes elsewhere do not count toward the limit
with open(os.path.join(big, "w.c"), "w") as f:
    f.write("int w(int a) {\n  return a < 3;\n}\n")
subprocess.run(git + ["add", "w.c"], cwd=big, check=True)
subprocess.run(git + ["commit", "-qm", "w", "--", "w.c"], cwd=big, check=True, capture_output=True)
with open(os.path.join(big, "w.c"), "w") as f:
    f.write("int w(int a) {\n  return a <= 3;\n}\n")
res = run([tmtc, "list", "--dir", big, "--no-config", "--format", "json", "--since", "HEAD", "w.c"])
assert res.returncode == 0 and {(fd["file"], fd["line"]) for fd in json.loads(res.stdout)["findings"]} == {("w.c", 2)}, \
    f"since with a target: rc={res.returncode} {res.stdout[:600]} {res.stderr[-600:]}"
print("[cli] S25 --since takes every changed hunk up to the limit, and refuses a larger diff.")
