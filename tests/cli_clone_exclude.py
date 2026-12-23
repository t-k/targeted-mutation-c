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
    # With exclusions given, the unmutated project is built in one more copy before the mutants
    assert len(copies) == total + 1, f"{ctx} copies={len(copies)}"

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

# A path the build or the tests need, left out: the unmutated project is built and tested in a copy
# first, so the run fails instead of counting every mutant as killed or non-viable
for case, extra_build, test_cmd in (("fixture", "", "./app && test -f fixtures/expected.txt"),
                                    ("header", " -Iinc -include cfg.h", "./app")):
    need = os.path.join(scratch, f"need-{case}")
    make_project(need, "absent")
    write(os.path.join(need, "fixtures/expected.txt"), "x\n")
    write(os.path.join(need, "inc/cfg.h"), "#define CFG 1\n")
    excl = "fixtures" if case == "fixture" else "inc"
    res = run([tmtc, "analyze", "--dir", need, "--no-config", "--source-only", "--format", "json", "--quiet",
               "--build-cmd", f"$CC -std=c11{extra_build} main.c lib.c -o app", "--test-cmd", test_cmd,
               "--clone-exclude", excl, "lib.c"])
    ctx = f"{case}: rc={res.returncode} {res.stderr[-800:]} {res.stdout[:1200]}"
    rep = json.loads(res.stdout)
    assert res.returncode == 1 and rep["evaluation"] == "baseline-failed", ctx
    assert "clone_exclude" in rep["error"], ctx
    assert ("build failed" if case == "header" else "tests failed") in rep["error"], ctx
    assert rep["summary"]["killed"] == 0 and rep["summary"]["non_viable"] == 0, ctx
# --audit rebuilds probed mutants in such copies, so the copy is checked for it too
need = os.path.join(scratch, "need-audit")
make_project(need, "absent")
write(os.path.join(need, "fixtures/expected.txt"), "x\n")
res = run([tmtc, "analyze", "--dir", need, "--no-config", "--format", "json", "--quiet", "--audit", "4",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app && test -f fixtures/expected.txt",
           "--clone-exclude", "fixtures", "lib.c"])
ctx = f"audit: rc={res.returncode} {res.stderr[-800:]} {res.stdout[:1200]}"
rep = json.loads(res.stdout)
assert res.returncode == 1 and rep["evaluation"] == "baseline-failed" and "clone_exclude" in rep["error"], ctx
print("[cli] S19 a path the build or tests need is reported before any mutant runs.")

# Exclusions are length-prefixed in the fingerprint: one exclusion "a|CX:b" is not "a" plus "b"
ckpt2 = os.path.join(scratch, "ck2.jsonl")
ck_args2 = [a if a != ckpt else ckpt2 for a in ck_args]
res = run(ck_args2 + ["--clone-exclude", "a|CX:b"])
assert res.returncode == 0, res.stderr
res = run(ck_args2 + ["--clone-exclude", "a", "--clone-exclude", "b"])
assert res.returncode == 1 and "fingerprint mismatch" in res.stdout + res.stderr, \
    f"rc={res.returncode} {res.stderr} {res.stdout[:800]}"
print("[cli] S19 the fingerprint tells one exclusion with '|CX:' from two.")

# A work directory that cannot be left out of the copy (the project itself, or a path inside it too
# long for an exclusion) would be cloned into itself: every mutant is an error instead
wd = os.path.join(scratch, "wd")
os.makedirs(wd)
make_project(wd, "absent")
long_dir = os.path.join(wd, *(["d" * 60] * 5))
for label, work in (("project root", wd), ("long path", long_dir)):
    res = run([tmtc, "analyze", "--dir", wd, "--no-config", "--source-only", "--format", "json", "--quiet",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "--work-dir", work, "lib.c"])
    ctx = f"{label}: rc={res.returncode} {res.stderr[-800:]} {res.stdout[:1200]}"
    rep = json.loads(res.stdout)
    assert res.returncode == 3 and rep["summary"]["incomplete"] == rep["summary"]["mutants_total"] > 0, ctx
    assert all("work directory" in (fd.get("detail") or "") for fd in rep["findings"]), ctx
print("[cli] S19 a work directory that cannot be excluded is an error, not a self-copy.")

# On a case-insensitive volume (the macOS default) another spelling names the same directory
ci = os.path.join(scratch, "case")
make_project(ci, "absent")
if os.path.exists(os.path.join(ci, "BUILD", "FUZZ", "flib.c")):
    res = run([tmtc, "analyze", "--dir", ci, "--no-config", "--source-only", "--format", "json", "--quiet",
               "--build-cmd", "$CC -std=c11 main.c build/fuzz/flib.c -o app", "--test-cmd", "./app",
               "--clone-exclude", "BUILD/Fuzz", "build/fuzz/flib.c"])
    ctx = f"rc={res.returncode} {res.stderr[-800:]} {res.stdout[:1200]}"
    rep = json.loads(res.stdout)
    assert res.returncode == 3 and all("clone_exclude" in (fd.get("detail") or "") for fd in rep["findings"]), ctx
    print("[cli] S19 exclusions match without case on a case-insensitive volume.")
else:
    print("[cli] S19 skipped the case-insensitive check: the scratch volume is case-sensitive.")

# An incremental build: the copy holds the outputs the baseline built, so the check must rebuild
# the sources mutants will touch, or a header the build needs is missed (make would do nothing)
inc = os.path.join(scratch, "need-incremental")
make_project(inc, "absent")
write(os.path.join(inc, "inc/cfg.h"), "#define CFG 1\n")
write(os.path.join(inc, "Makefile"), "app: main.c lib.c\n\t$(CC) -std=c11 -include inc/cfg.h main.c lib.c -o app\n")
res = run([tmtc, "analyze", "--dir", inc, "--no-config", "--source-only", "--format", "json", "--quiet",
           "--build-cmd", "make -s", "--test-cmd", "./app", "--clone-exclude", "inc", "lib.c"])
ctx = f"incremental: rc={res.returncode} {res.stderr[-800:]} {res.stdout[:1200]}"
rep = json.loads(res.stdout)
assert res.returncode == 1 and rep["evaluation"] == "baseline-failed" and "build failed" in rep["error"], ctx
print("[cli] S19 the copy check rebuilds the sources mutants touch, so an incremental build is checked too.")

# ... and only those: a probed source is not rewritten in a copy, so the check leaves its object
# alone. Here oth.c needs the left-out inc/ to compile, but its object from a plain build is reused;
# lib.c goes into two programs, so its mutants are rebuilt from source.
only = os.path.join(scratch, "touch-only-replayed")
write(os.path.join(only, "lib.c"), LIB)
write(os.path.join(only, "oth.c"), "#ifndef CFG\n#error needs inc/cfg.h\n#endif\nint oth_lt(int x) {\n  return x < 3;\n}\n")
write(os.path.join(only, "inc/cfg.h"), "#define CFG 1\n")
write(os.path.join(only, "main.c"), "int lib_ge(int x);\nint oth_lt(int x);\n"
      "int main(void) { return (lib_ge(4) == 0 && lib_ge(5) == 1 && oth_lt(2) == 1 && oth_lt(3) == 0) ? 0 : 1; }\n")
write(os.path.join(only, "main2.c"), MAIN)
rules = [("lib_a.o", "lib.c", ""), ("lib_b.o", "lib.c", ""), ("oth.o", "oth.c", "-include inc/cfg.h "),
         ("main.o", "main.c", ""), ("main2.o", "main2.c", "")]
mk = "O := obj/$(notdir $(CC))\nall: app app2\n"
for obj, src_c, extra in rules:
    mk += f"$(O)/{obj}: {src_c}\n\t@mkdir -p $(O)\n\t$(CC) {extra}-c {src_c} -o $@\n"
mk += "app: $(O)/main.o $(O)/lib_a.o $(O)/oth.o\n\t$(CC) $^ -o app\napp2: $(O)/main2.o $(O)/lib_b.o\n\t$(CC) $^ -o app2\n"
write(os.path.join(only, "Makefile"), mk)
# the compiler source replays build with (TMT_REAL_CC, else clang on macOS and cc elsewhere)
replay_cc = os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if sys.platform == "darwin" else "cc")
pre = run(["make", "-s", f"CC={os.path.join(os.path.dirname(tmtc), 'tmt-source-cc')}"], cwd=only)
assert pre.returncode == 0, pre.stderr
res = run([tmtc, "analyze", "--dir", only, "--no-config", "--format", "json", "--quiet",
           "--build-cmd", 'case "$CC" in *tmt-cc*) make -s -B;; *) make -s;; esac', "--test-cmd", "./app && ./app2",
           "--clone-exclude", "inc", "lib.c", "oth.c"])
rep = json.loads(res.stdout)
ctx = f"touch only replayed: rc={res.returncode} {res.stderr[-800:]} " + \
    str([(fd["file"], fd["replacement"], fd["verdict"], fd.get("detail")) for fd in rep["findings"]
         if fd["verdict"] not in ("killed",)])
assert res.returncode == 0 and rep["evaluation"] == "complete", ctx
ev = {(fd["file"], fd["evidence"]) for fd in rep["findings"]}
assert ("lib.c", "source-replay") in ev and ("oth.c", "replayed") in ev, ctx
print("[cli] S19 the copy check touches only the sources rebuilt there.")

# A run resumed with --audit rebuilds survivors from the checkpoint in a copy: it checks the copy
# first (the fingerprint leaves --audit out), and does not report a disagreement for each
aud = os.path.join(scratch, "audit-resume")
write(os.path.join(aud, "lib.c"), LIB)
write(os.path.join(aud, "main.c"), "int lib_ge(int x);\nint main(void) { return lib_ge(6) == 1 ? 0 : 1; }\n")
write(os.path.join(aud, "inc/cfg.h"), "#define CFG 1\n")
aud_args = [tmtc, "analyze", "--dir", aud, "--no-config", "--format", "json", "--quiet",
            "--build-cmd", "$CC -std=c11 -include inc/cfg.h main.c lib.c -o app", "--test-cmd", "./app; exit 0",
            "--clone-exclude", "inc", "--checkpoint", os.path.join(scratch, "audit-resume.ck"), "lib.c"]
res = run(aud_args)
rep = json.loads(res.stdout)
# every mutant survives (the tests check nothing), so only survivors are there to audit
assert res.returncode == 2 and rep["summary"]["survived"] == rep["summary"]["mutants_total"] > 0, \
    f"audit first run: rc={res.returncode} {res.stdout[:1200]}"
res = run(aud_args + ["--audit", "1"])
ctx = f"audit resume: rc={res.returncode} {res.stderr[-800:]} {res.stdout[:1500]}"
rep = json.loads(res.stdout)
assert res.returncode == 1 and rep["evaluation"] == "baseline-failed" and "in the build copy" in rep["error"], ctx
assert not any(fd["verdict"] == "audit-disagreement" for fd in rep["findings"]), ctx
print("[cli] S19 a run resumed with --audit checks the copy before rebuilding survivors there.")

# A signal while the copy is checked is an interrupted run (128+N), not a failed baseline
import signal
import time
intr = os.path.join(scratch, "interrupt")
make_project(intr, "absent")
marker = os.path.join(scratch, "interrupt-in-copy")
test_cmd = f"if [ \"$(pwd -P)\" != \"{os.path.realpath(intr)}\" ]; then touch {marker}; sleep 30; fi; ./app"
proc = subprocess.Popen([tmtc, "analyze", "--dir", intr, "--no-config", "--source-only", "--format", "json", "--quiet",
                         "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", test_cmd,
                         "--clone-exclude", "bigout", "lib.c"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
deadline = time.time() + 60
while not os.path.exists(marker) and time.time() < deadline and proc.poll() is None:
    time.sleep(0.1)
assert os.path.exists(marker), "the copy check never ran the tests"
proc.send_signal(signal.SIGINT)
out, err = proc.communicate(timeout=60)
rep = json.loads(out)
ctx = f"interrupt: rc={proc.returncode} {err[-800:]} {out[:1200]}"
assert proc.returncode == 130 and rep["evaluation"] != "baseline-failed" and rep["summary"]["interrupted"], ctx
assert rep["summary"]["killed"] == 0, ctx
print("[cli] S19 a signal during the copy check ends the run as interrupted.")

# A saved verdict must not come back once tmt:ignore covers the mutant, nor once the work directory
# (an implicit exclusion) moves into the project
for label, change in (("tmt:ignore", "ignore"), ("work directory", "workdir")):
    cp = os.path.join(scratch, f"ck-{change}")
    make_project(cp, "absent")
    ck3 = os.path.join(scratch, f"ck-{change}.jsonl")
    base_args = [tmtc, "analyze", "--dir", cp, "--no-config", "--source-only", "--format", "json", "--quiet",
                 "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "--checkpoint", ck3, "lib.c"]
    res = run(base_args)
    assert res.returncode == 0, res.stderr
    extra = []
    if change == "ignore":
        write(os.path.join(cp, "lib.c"), LIB.replace("x >= 5;", "x >= 5; // tmt:ignore[comparison-negation] why"))
    else:
        extra = ["--work-dir", os.path.join(cp, "fixtures")]
    res = run(base_args + extra)
    assert res.returncode == 1 and "fingerprint mismatch" in res.stdout + res.stderr, \
        f"{label}: rc={res.returncode} {res.stderr} {res.stdout[:800]}"
print("[cli] S19 the fingerprint covers tmt:ignore and the work directory's exclusion.")
