#!/usr/bin/env python3
"""PICT matrix for clone exclusions (verification/pict/clone_exclude.tsv).

A source mutant is rebuilt in a copy of the project. --clone-exclude / clone_exclude leave
project paths out of that copy; .git, .worktree, .claude/worktrees and a work directory inside
the project are always left out. The build command records what each copy holds, and the test
checks it against the expected tree.

Columns:
  Source     where the exclusion comes from (none, cli, toml, both = the same path in both)
  Shape      nested_dir (build/fuzz), top_dir (bigout), file (build/big.dat),
             missing (a path that does not exist), dotted (./build//fuzz/), na (no exclusion)
  Worktrees  whether .claude/worktrees exists in the project
  Target     the mutated source: top_level (lib.c), descended_dir (build/src/blib.c, inside a
             directory copied entry by entry), excluded (a source inside the excluded path)
  WorkDir    temp (tmtc's default) or inside (--work-dir .tmtwork in the project)

Usage: cli_clone_exclude.py <tmtc> <scratch dir> <pict tsv>
"""
import csv
import json
import os
import subprocess
import sys

tmtc, scratch, pict_tsv = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]

LIB = "int lib_ge(int x) {\n  return x >= 5;\n}\n"
MAIN = "int lib_ge(int x);\nint main(void) { return (lib_ge(4) == 0 && lib_ge(5) == 1 && lib_ge(6) == 1) ? 0 : 1; }\n"
OLD_TIME = 1577836800  # 2020-01-01: a directory copied entry by entry must keep it

# Records, from every copy the build runs in (not the project itself), which paths exist and the
# mode and times of build/
PROBE = r'''
import json, os, sys, uuid
report_dir, project = sys.argv[1], sys.argv[2]
if os.path.realpath(os.getcwd()) == project:
    sys.exit(0)
paths = sys.argv[3:]
st = os.lstat("build")
out = {"present": [p for p in paths if os.path.lexists(p)],
       "build_mode": st.st_mode & 0o7777, "build_mtime": int(st.st_mtime)}
with open(os.path.join(report_dir, uuid.uuid4().hex + ".json"), "w") as f:
    json.dump(out, f)
'''

SHAPE_PATH = {
    "nested_dir": "build/fuzz",
    "top_dir": "bigout",
    "file": "build/big.dat",
    "missing": "build/nothing-here",
    "dotted": "./build//fuzz/",
}
SHAPE_NORMALIZED = {"dotted": "build/fuzz"}
EXCLUDED_TARGET = {"nested_dir": "build/fuzz/flib.c", "dotted": "build/fuzz/flib.c", "top_dir": "bigout/olib.c"}
TARGETS = {"top_level": "lib.c", "descended_dir": "build/src/blib.c"}

TRACKED = ["lib.c", "main.c", "probe.py", "build/src/blib.c", "build/keep.txt", "build/big.dat",
           "build/fuzz/corpus/c1", "build/fuzz/flib.c", "bigout/o.txt", "bigout/olib.c",
           ".claude/settings.json", ".claude/worktrees", ".claude/worktrees/wt1/build/x", ".tmtwork"]


def write(path, body):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w") as f:
        f.write(body)


def make_project(root, worktrees):
    write(os.path.join(root, "lib.c"), LIB)
    write(os.path.join(root, "main.c"), MAIN)
    write(os.path.join(root, "probe.py"), PROBE)
    write(os.path.join(root, "build/src/blib.c"), LIB)
    write(os.path.join(root, "build/keep.txt"), "keep\n")
    write(os.path.join(root, "build/big.dat"), "x" * 4096)
    for i in range(1, 4):
        write(os.path.join(root, f"build/fuzz/corpus/c{i}"), f"corpus {i}\n")
    write(os.path.join(root, "build/fuzz/flib.c"), LIB)
    write(os.path.join(root, "bigout/o.txt"), "out\n")
    write(os.path.join(root, "bigout/olib.c"), LIB)
    write(os.path.join(root, ".claude/settings.json"), "{}\n")
    if worktrees == "present":
        write(os.path.join(root, ".claude/worktrees/wt1/build/x"), "other worktree\n")
    os.chmod(os.path.join(root, "build"), 0o750)
    os.utime(os.path.join(root, "build"), (OLD_TIME, OLD_TIME))


def run(args, cwd=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=300, cwd=cwd)


rows = []
with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert rows, "empty PICT table"

for idx, row in enumerate(rows):
    src, shape, worktrees, target, workdir = row["Source"], row["Shape"], row["Worktrees"], row["Target"], row["WorkDir"]
    proj = os.path.realpath(os.path.join(scratch, f"row{idx}"))
    reports = os.path.join(scratch, f"row{idx}-reports")
    os.makedirs(proj)
    os.makedirs(reports)
    make_project(proj, worktrees)

    target_file = EXCLUDED_TARGET[shape] if target == "excluded" else TARGETS[target]
    excl = SHAPE_PATH.get(shape)
    args = [tmtc, "analyze", "--dir", proj, "--source-only", "--format", "json", "--quiet",
            "--build-cmd", f"python3 probe.py {reports} {proj} {' '.join(TRACKED)} && $CC -std=c11 main.c {target_file} -o app",
            "--test-cmd", "./app"]
    if src in ("toml", "both"):
        write(os.path.join(proj, "tmt.toml"), f'clone_exclude = "{excl}"\n')
    else:
        args.append("--no-config")
    if src in ("cli", "both"):
        args += ["--clone-exclude", excl]
    if workdir == "inside":
        args += ["--work-dir", os.path.join(proj, ".tmtwork")]
    args.append(target_file)

    res = run(args)
    ctx = f"row {idx} {row}: rc={res.returncode} stderr={res.stderr[-1500:]} stdout={res.stdout[:1500]}"
    rep = json.loads(res.stdout)
    total = rep["summary"]["mutants_total"]
    assert total >= 3, ctx

    if target == "excluded":
        # Nothing is built: every mutant is an error naming the exclusion, and the run is incomplete
        assert res.returncode == 3, ctx
        assert rep["summary"]["incomplete"] == total, ctx
        assert all(fd["verdict"] == "error" for fd in rep["findings"]), ctx
        assert all("clone_exclude" in (fd.get("detail") or "") for fd in rep["findings"]), ctx
        assert os.listdir(reports) == [], ctx
        continue

    assert res.returncode == 0, ctx
    assert rep["summary"]["killed"] == total, ctx
    copies = [json.load(open(os.path.join(reports, n))) for n in sorted(os.listdir(reports))]
    assert len(copies) == total, f"{ctx} copies={len(copies)}"

    excluded = {".claude/worktrees", ".claude/worktrees/wt1/build/x", ".tmtwork"}
    norm = SHAPE_NORMALIZED.get(shape, excl)
    if norm:
        excluded |= {p for p in TRACKED if p == norm or p.startswith(norm + "/")}
    for copy in copies:
        present = set(copy["present"])
        for p in TRACKED:
            exists_in_project = os.path.lexists(os.path.join(proj, p))
            want = exists_in_project and p not in excluded
            assert (p in present) == want, f"{ctx} path={p} in copy={p in present} want={want}"
        assert copy["build_mode"] == 0o750, f"{ctx} build mode {oct(copy['build_mode'])}"
        # build/ is recreated entry by entry when an exclusion lies below it; it must keep its times
        # then (a directory cloned whole gets clonefile's own times on APFS)
        if norm and norm.startswith("build/"):
            assert copy["build_mtime"] == OLD_TIME, f"{ctx} build mtime {copy['build_mtime']}"
print(f"[cli] S19 clone exclusion PICT matrix: {len(rows)}/{len(rows)} rows verified.")

# Invalid exclusions are rejected before anything runs
base = os.path.join(scratch, "invalid")
os.makedirs(base)
make_project(base, "absent")
common = [tmtc, "analyze", "--dir", base, "--source-only", "--build-cmd", "true", "--test-cmd", "true", "lib.c"]
for bad, needle in (("../outside", "'..'"), ("/abs", "relative"), ("", "empty"), (".", "whole project"),
                    ("a/../b", "'..'")):
    res = run(common + ["--no-config", "--clone-exclude", bad])
    assert res.returncode == 1 and needle in res.stderr, f"--clone-exclude {bad!r}: rc={res.returncode} {res.stderr}"
res = run(common + ["--no-config", "--clone-exclude"])
assert res.returncode == 1 and "requires a value" in res.stderr, res.stderr
write(os.path.join(base, "tmt.toml"), 'clone_exclude = "/etc"\n')
res = run(common)
assert res.returncode == 1 and "tmt.toml:1:" in res.stderr and "relative" in res.stderr, res.stderr
write(os.path.join(base, "tmt.toml"), "".join(f'clone_exclude = "d{i}"\n' for i in range(17)))
res = run(common)
assert res.returncode == 1 and "maximum 16" in res.stderr, res.stderr
# Repeating a path (in another spelling) does not use up the limit
write(os.path.join(base, "tmt.toml"), "".join(f'clone_exclude = "d{i}"\n' for i in range(16)) + 'clone_exclude = "./d0/"\n')
res = run([tmtc, "list", "--dir", base, "lib.c"])
assert res.returncode == 0, res.stderr
os.remove(os.path.join(base, "tmt.toml"))
print("[cli] S19 invalid, duplicate and over-limit clone exclusions verified.")

# The exclusions are part of the checkpoint fingerprint: what a copy leaves out can decide a verdict
ck = os.path.join(scratch, "ck")
os.makedirs(ck)
make_project(ck, "absent")
ckpt = os.path.join(scratch, "ck.jsonl")
ck_args = [tmtc, "analyze", "--dir", ck, "--no-config", "--source-only", "--format", "json", "--quiet",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "--checkpoint", ckpt, "lib.c"]
res = run(ck_args + ["--clone-exclude", "bigout"])
assert res.returncode == 0, res.stderr
res = run(ck_args + ["--clone-exclude", "bigout"])
assert res.returncode == 0, res.stderr
res = run(ck_args + ["--clone-exclude", "build/fuzz"])
assert res.returncode == 1 and "fingerprint mismatch" in res.stdout + res.stderr, \
    f"rc={res.returncode} {res.stderr} {res.stdout[:800]}"
print("[cli] S19 clone exclusions are part of the checkpoint fingerprint.")
