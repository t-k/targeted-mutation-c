#!/usr/bin/env python3
"""Each build and test command runs with a TMPDIR of its own, removed when it ends; what a failing
test leaves at a fixed path is named after the run; a run that stops early says why on stderr.

The PICT table (verification/pict/tmpdir.tsv) combines:
  Mode     private (default), shared_cli (--shared-tmpdir), shared_toml (isolate_tmpdir = false)
  Base     the inherited TMPDIR: unset, absolute, relative (to the launch directory), inside_project
  Leaves   what the test leaves: nothing, link_and_locked (a link to an outside directory and a
           directory it cannot list), fixed_path (an entry beside TMPDIR when a mutant fails it)
  Profile  targeted (probes) or source_only (rebuilt copies)
  Jobs     1 or 4

Usage: cli_tmpdir.py <tmtc> <scratch dir> [<pict tsv>]
"""
import csv
import shutil
import json
import os
import subprocess
import sys

tmtc, scratch = os.path.abspath(sys.argv[1]), os.path.realpath(sys.argv[2])
pict_tsv = sys.argv[3] if len(sys.argv) > 3 else None

LIB = "int lib_ge(int x) {\n  return x >= 5;\n}\n"
MAIN = "int lib_ge(int x);\nint main(void) { return (lib_ge(4) == 0 && lib_ge(5) == 1 && lib_ge(6) == 1) ? 0 : 1; }\n"


def write(path, body):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w") as f:
        f.write(body)


def project(name):
    root = os.path.join(scratch, name)
    write(os.path.join(root, "lib.c"), LIB)
    write(os.path.join(root, "main.c"), MAIN)
    return root


def run(args, base, extra_env=None):
    env = dict(os.environ, TMPDIR=base)
    env.update(extra_env or {})
    return subprocess.run(args, capture_output=True, text=True, timeout=600, env=env)


def owned(base):
    return sorted(e for e in os.listdir(base) if os.lstat(os.path.join(base, e)).st_uid == os.getuid())


def pict_row(idx, row):
    mode, base_kind, leaves, profile, jobs = row["Mode"], row["Base"], row["Leaves"], row["Profile"], row["Jobs"]
    ctx = f"row {idx} {row}"
    root = project(f"pict{idx}")
    launch = os.path.join(scratch, f"pict{idx}-launch")
    os.makedirs(launch)
    env = dict(os.environ)
    env.pop("TMPDIR", None)
    if base_kind == "unset":
        real_base = os.path.realpath("/tmp")
    elif base_kind == "absolute":
        real_base = os.path.join(scratch, f"pict{idx}-tmp")
        os.makedirs(real_base)
        env["TMPDIR"] = real_base
    elif base_kind == "relative":
        real_base = os.path.join(launch, "rel")
        os.makedirs(real_base)
        env["TMPDIR"] = "rel"
    else:
        real_base = os.path.join(root, "tmp")
        os.makedirs(real_base)
        env["TMPDIR"] = real_base
    log = os.path.join(scratch, f"pict{idx}.log")
    copied = os.path.join(scratch, f"pict{idx}-copied")
    outside = os.path.join(scratch, f"pict{idx}-outside")
    os.makedirs(outside)
    write(os.path.join(outside, "sentinel"), "keep\n")
    os.chmod(outside, 0o750)
    tag = f"0tmt-s24-p{idx}-{os.getpid()}-"  # sorts first among the names the warning shows
    t = '"${TMPDIR:-/tmp}"'
    parts = [f'printf "%s\\n" "${{TMPDIR:-}}" >> {log}']
    if leaves == "link_and_locked":
        # names of their own (mktemp): with a shared TMPDIR a reused process id would meet the
        # leftovers of an earlier command
        parts.append(f'{{ L=$(mktemp -u {t}/{tag}link-XXXXXX) && ln -s {outside} "$L" && D=$(mktemp -d {t}/{tag}locked-XXXXXX) && '
                     f'touch "$D/f" && chmod 000 "$D"; }} || exit 97')
    # a build copy holds another command's TMPDIR (under tmp/ or .tmt-c-work/)
    parts.append(f'if [ "$(pwd -P)" != "{root}" ] && {{ [ -e .tmt-c-work ] || /bin/ls tmp 2>/dev/null | grep -q "^tmt[.]"; }}; '
                 f'then touch {copied}; fi')
    on_fail = f"mkdir -p {real_base}/{tag}left-$$; " if leaves == "fixed_path" else ""
    parts.append(f"./app || {{ {on_fail}exit 1; }}")
    test_cmd = "; ".join(parts)
    # the build records its TMPDIR too: each build and test has one of its own
    build_cmd = f'printf "%s\\n" "${{TMPDIR:-}}" >> {log}; $CC -std=c11 main.c lib.c -o app'
    args = [tmtc, "analyze", "--dir", root, "--format", "json", "-j", jobs]
    if mode == "shared_toml":
        write(os.path.join(root, "tmt.toml"), "isolate_tmpdir = false\n")
    else:
        args.append("--no-config")
    if mode == "shared_cli":
        args.append("--shared-tmpdir")
    if profile == "source_only":
        args.append("--source-only")
    elif jobs == "4":
        args.append("--progress")
    args += ["--build-cmd", build_cmd, "--test-cmd", test_cmd, "lib.c"]
    res = subprocess.run(args, capture_output=True, text=True, timeout=600, cwd=launch, env=env)
    ctx += f" rc={res.returncode} {res.stderr[-1200:]} {res.stdout[:600]}"
    try:
        rep = json.loads(res.stdout)
        assert res.returncode == 0 and rep["summary"]["killed"] > 0 and rep["summary"]["incomplete"] == 0, ctx
        if jobs == "4":
            serial = profile == "source_only" and mode != "private" and base_kind == "inside_project"
            assert ("jobs=1," if serial else "jobs=4,") in res.stderr, ctx
        with open(log) as f:
            seen = [ln.rstrip("\n") for ln in f]
        assert seen, ctx
        if mode == "private":
            # each command had its own, under the inherited one made absolute (under .tmt-c-work/tmp
            # when that lies in the project), and none is left
            # (under .tmt-c-work/tmp/run.XXXXXXXX, this run's own, when the base lies in the project)
            def under(p):
                if base_kind == "inside_project":
                    run_dir = os.path.dirname(p)
                    return os.path.dirname(run_dir) == os.path.join(root, ".tmt-c-work", "tmp") and \
                        os.path.basename(run_dir).startswith("run.")
                return os.path.dirname(p) == real_base
            assert all(under(p) and os.path.basename(p).startswith("tmt.") for p in seen), (seen, ctx)
            assert len(seen) >= 2 and len(set(seen)) == len(seen) and not any(os.path.exists(p) for p in seen), ctx
            # only the compile records a source-only run keeps for the next one stay there
            work = os.path.join(root, ".tmt-c-work")
            kept = {".gitignore", "compiles"} if profile == "source_only" else None
            assert (set(os.listdir(work)) if os.path.exists(work) else None) == kept, f"{ctx}: .tmt-c-work was left"
            assert not os.path.exists(copied), f"{ctx}: a build copy holds another command's TMPDIR"
        else:
            # the inherited one, made absolute when it was relative
            assert set(seen) == {"" if base_kind == "unset" else real_base}, (seen, ctx)
        assert os.path.exists(os.path.join(outside, "sentinel")) and (os.stat(outside).st_mode & 0o777) == 0o750, ctx
        if leaves == "fixed_path":
            assert f"appeared in {real_base} during the run" in res.stderr and f"{tag}left-" in res.stderr, ctx
            # once, also when TMPDIR is /tmp itself
            assert res.stderr.count(f"appeared in {real_base} during the run") == 1, ctx
        if mode == "private" and leaves != "fixed_path" and base_kind != "unset":
            assert f"appeared in {real_base} " not in res.stderr, ctx
        assert "could not be removed whole" not in res.stderr, ctx
    finally:
        for e in os.listdir(real_base):
            if e.startswith(tag):
                p = os.path.join(real_base, e)
                if os.path.isdir(p) and not os.path.islink(p):
                    os.chmod(p, 0o700)
                    shutil.rmtree(p)
                else:
                    os.remove(p)


if pict_tsv:
    with open(pict_tsv, newline="") as f:
        rows = list(csv.DictReader(f, delimiter="\t"))
    assert rows, "empty PICT table"
    for idx, row in enumerate(rows):
        pict_row(idx, row)
    print(f"[cli] S24 TMPDIR PICT matrix: {len(rows)}/{len(rows)} rows verified.")

# Some projects create the shared temporary directory during the baseline build.
root = project("late-tmpdir")
late = os.path.join(root, "tmp")
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--source-only",
           "--shared-tmpdir", "-j", "4", "--build-cmd", 'mkdir -p "$TMPDIR" && $CC main.c lib.c -o app',
           "--test-cmd", "./app", "lib.c"], late)
assert res.returncode == 0 and "jobs=1," in res.stderr, res

# A test that records its TMPDIR, fills it (with a directory it cannot write to), and on failure
# leaves an entry at a fixed path in the shared temporary directory
for mode in ("private", "shared"):
    root = project(mode)
    base = os.path.join(scratch, f"tmp-{mode}")
    os.makedirs(base)
    log = os.path.join(scratch, f"{mode}.log")
    test_cmd = (f'printf "%s\\n" "$TMPDIR" >> {log}; mkdir -p "$TMPDIR/sub/deep" && touch "$TMPDIR/sub/deep/f" && '
                f'chmod 0500 "$TMPDIR/sub"; ./app || {{ mkdir -p {base}/left-$$; exit 1; }}')
    args = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json",
            "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", test_cmd, "lib.c"]
    if mode == "shared":
        args.append("--shared-tmpdir")
    res = run(args, base)
    ctx = f"{mode}: rc={res.returncode} {res.stderr[-1500:]} {res.stdout[:800]}"
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["summary"]["killed"] > 0, ctx
    with open(log) as f:
        seen = [ln.strip().rstrip("/") for ln in f if ln.strip()]
    assert seen, ctx
    left = [e for e in owned(base) if e.startswith("left-")]
    assert left, ctx
    if mode == "private":
        # every command had its own, under the inherited one, and none is left
        assert all(os.path.dirname(p) == base and os.path.basename(p).startswith("tmt.") for p in seen), (seen, ctx)
        assert len(set(seen)) == len(seen), (seen, ctx)
        assert not any(os.path.exists(p) for p in seen), ctx
        assert all(e.startswith("left-") for e in owned(base)), (owned(base), ctx)
    else:
        assert set(seen) == {base}, (seen, ctx)
        for p in ("sub/deep", "sub"):
            os.chmod(os.path.join(base, p), 0o700)
    # the entries the failing test left are named
    assert f"appeared in {base} during the run" in res.stderr and "left-" in res.stderr, ctx

# --quiet names nothing; isolate_tmpdir = false in tmt.toml is --shared-tmpdir
root = project("quiet")
base = os.path.join(scratch, "tmp-quiet")
os.makedirs(base)
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
           "--test-cmd", f"./app || {{ mkdir -p {base}/left-$$; exit 1; }}", "lib.c"], base)
assert res.returncode == 0 and "appeared in" not in res.stderr and any(e.startswith("left-") for e in owned(base)), \
    f"quiet: rc={res.returncode} {res.stderr[-800:]}"
root = project("toml")
base = os.path.join(scratch, "tmp-toml")
os.makedirs(base)
log = os.path.join(scratch, "toml.log")
write(os.path.join(root, "tmt.toml"),
      f'build_cmd = "$CC -std=c11 main.c lib.c -o app"\ntest_cmd = "echo $TMPDIR >> {log}; ./app"\nisolate_tmpdir = false\n')
res = run([tmtc, "analyze", "--dir", root, "--format", "json", "--quiet", "lib.c"], base)
with open(log) as f:
    seen = {ln.strip().rstrip("/") for ln in f if ln.strip()}
assert res.returncode == 0 and seen == {base}, f"toml: rc={res.returncode} {seen} {res.stderr[-800:]}"

# A relative TMPDIR names the same directory for tmtc and for commands run in the project
root = project("relative")
launch = os.path.join(scratch, "launch")
os.makedirs(os.path.join(launch, "rel"))
log = os.path.join(scratch, "relative.log")
res = subprocess.run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
                      "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
                      "--test-cmd", f'printf "%s\\n" "$TMPDIR" >> {log}; test -d "$TMPDIR" && ./app', "lib.c"],
                     capture_output=True, text=True, timeout=600, cwd=launch, env=dict(os.environ, TMPDIR="rel"))
with open(log) as f:
    seen = [ln.strip() for ln in f if ln.strip()]
assert res.returncode == 0 and seen and all(p.startswith(os.path.join(launch, "rel") + "/tmt.") for p in seen), \
    f"relative: rc={res.returncode} {seen[:3]} {res.stderr[-800:]}"

# Cleanup removes links, not what they point to, and leaves an outside directory's mode alone
root = project("links")
base = os.path.join(scratch, "tmp-links")
outside = os.path.join(scratch, "outside")
os.makedirs(base)
os.makedirs(outside)
write(os.path.join(outside, "sentinel"), "keep\n")
os.chmod(outside, 0o750)
test_cmd = (f'ln -s {outside} "$TMPDIR/link" && mkdir "$TMPDIR/locked" && touch "$TMPDIR/locked/f" && '
            f'chmod 000 "$TMPDIR/locked" && ./app')
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", test_cmd, "lib.c"], base)
assert res.returncode == 0, f"links: {res.stderr[-800:]}"
assert os.path.exists(os.path.join(outside, "sentinel")) and (os.stat(outside).st_mode & 0o777) == 0o750, "outside touched"
assert owned(base) == [], f"links: left {owned(base)}"
assert "could not be removed whole" not in res.stderr, res.stderr[-800:]

# What cleanup cannot remove is reported (an immutable file: macOS lets its owner set the flag)
if sys.platform == "darwin":
    root = project("stuck")
    base = os.path.join(scratch, "tmp-stuck")
    os.makedirs(base)
    res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
               "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
               "--test-cmd", 'touch "$TMPDIR/stuck" && chflags uchg "$TMPDIR/stuck"; ./app', "lib.c"], base)
    assert "left a TMPDIR that could not be removed whole (first: " + base + "/tmt." in res.stderr, res.stderr[-800:]
    subprocess.run(["chflags", "-R", "nouchg", base], check=True)

# The TMPDIR mode is part of the checkpoint's fingerprint: a test may pass in one and not the other
root = project("ck")
base = os.path.join(scratch, "tmp-ck")
os.makedirs(base)
ck_args = [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app",
           "--checkpoint", os.path.join(scratch, "ck.ck"), "lib.c"]
assert run(ck_args, base).returncode == 0
res = run(ck_args + ["--shared-tmpdir"], base)
assert res.returncode == 1 and "fingerprint mismatch" in res.stdout + res.stderr, res.stderr[-800:]

# A TMPDIR the user may write and search but not list (mode 0300): the commands' own are still removed
if os.getuid() != 0:
    root = project("wonly")
    wonly = os.path.join(scratch, "wonly-tmp")
    os.makedirs(wonly)
    os.chmod(wonly, 0o300)
    try:
        res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
                   "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
                   "--test-cmd", 'mkdir "$TMPDIR/d" && touch "$TMPDIR/d/f" && ./app', "lib.c"], wonly)
    finally:
        os.chmod(wonly, 0o700)
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["summary"]["incomplete"] == 0, f"wonly: {[(fd['verdict'], fd.get('detail')) for fd in rep['findings']]} {res.stderr[-600:]}"
    assert os.listdir(wonly) == [], f"wonly: left behind: {os.listdir(wonly)}"

# With TMPDIR inside the project, the commands' own TMPDIRs go to .tmt-c-work/tmp, which no build copy
# takes, and what the project keeps under TMPDIR is copied: a fixture there is no reason to kill a
# mutant (every mutant was killed when the copies left TMPDIR out)
root = project("inside")
write(os.path.join(root, "main.c"), "int lib_ge(int x);\nint main(void) { return lib_ge(6) == 1 ? 0 : 1; }\n")
inside = os.path.join(root, "tmp")
write(os.path.join(inside, "fixture"), "data\n")
marker = os.path.join(scratch, "inside-copied")
test_cmd = (f'echo x > "$TMPDIR/f"; if [ "$(pwd -P)" != "{root}" ] && {{ [ -e .tmt-c-work ] || /bin/ls tmp | grep -q "^tmt[.]"; }}; '
            f'then touch {marker}; fi; test -f tmp/fixture && ./app')
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--source-only", "-j", "4",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", test_cmd, "lib.c"], inside)
rep = json.loads(res.stdout)
assert res.returncode in (0, 2) and rep["summary"]["incomplete"] == 0, f"inside: {res.stdout[:1200]} {res.stderr[-800:]}"
assert rep["summary"]["source_replays"] > 0 and not os.path.exists(marker), "inside: another command's TMPDIR was copied"
assert rep["summary"]["survived"] > 0, f"inside: the fixture under TMPDIR was missing from the copies: {rep['summary']}"
assert sorted(os.listdir(inside)) == ["fixture"] and sorted(os.listdir(os.path.join(root, ".tmt-c-work"))) == [".gitignore", "compiles"], os.listdir(root)
# TMPDIR is the project itself
root = project("isroot")
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--source-only", "-j", "4",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app",
           "--test-cmd", f'if [ "$(pwd -P)" != "{root}" ] && [ -e .tmt-c-work ]; then touch {marker}-root; fi; ./app',
           "lib.c"], root)
rep = json.loads(res.stdout)
assert res.returncode == 0 and rep["summary"]["incomplete"] == 0, f"isroot: {res.stdout[:1200]} {res.stderr[-800:]}"
assert not os.path.exists(marker + "-root") and not any(e.startswith("tmt.") for e in os.listdir(root)), os.listdir(root)
# A command that moves its TMPDIR away and puts another directory in its place: cleanup leaves that
# one alone (it removed whatever held the name)
root = project("replaced")
base = os.path.join(scratch, "tmp-replaced")
os.makedirs(base)
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--build-cmd",
           "$CC -std=c11 main.c lib.c -o app", "--test-cmd",
           'mv "$TMPDIR" "$TMPDIR.moved" && mkdir "$TMPDIR" && echo keep > "$TMPDIR/sentinel"; ./app', "lib.c"], base)
assert res.returncode == 0, f"replaced: {res.stdout[:600]} {res.stderr[-600:]}"
kept = [e for e in os.listdir(base) if e.startswith("tmt.") and not e.endswith(".moved")]
assert kept and all(os.path.exists(os.path.join(base, e, "sentinel")) for e in kept), os.listdir(base)
assert "could not be removed whole" in res.stderr, res.stderr[-600:]

# A .tmt-c-work that is a link to another directory is not used: nothing is made there
root = project("worklink")
os.makedirs(os.path.join(root, "tmp"))
elsewhere = os.path.join(scratch, "worklink-elsewhere")
os.makedirs(elsewhere)
os.symlink(elsewhere, os.path.join(root, ".tmt-c-work"))
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--work-dir",
           os.path.join(scratch, "worklink-wd"), "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app",
           "lib.c"], os.path.join(root, "tmp"))
assert res.returncode == 1 and ".tmt-c-work/tmp" in res.stderr and os.listdir(elsewhere) == [], \
    f"worklink: rc={res.returncode} {res.stderr[-600:]} {os.listdir(elsewhere)}"
# Two runs on one project at once: each has its own directory, neither removes the other's
root = project("twice")
os.makedirs(os.path.join(root, "tmp"))
procs = []
for k in range(2):
    procs.append(subprocess.Popen(
        [tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--source-only", "-j", "2",
         "--work-dir", os.path.join(scratch, f"twice-wd{k}"), "--allow-concurrent-runs",
         # each run its own program: the linker removes its output before writing it, so a shared
         # one is briefly missing while the other run rebuilds it
         "--build-cmd", f"$CC -std=c11 main.c lib.c -o app{k}",
         "--test-cmd", 'case "$TMPDIR" in */.tmt-c-work/tmp/run.*/tmt.*) ;; *) exit 1;; esac; sleep 0.2; ./app' + str(k), "lib.c"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=dict(os.environ, TMPDIR=os.path.join(root, "tmp"))))
for pr in procs:
    out, err = pr.communicate(timeout=600)
    rep = json.loads(out)
    assert pr.returncode == 0 and rep["summary"]["killed"] == rep["summary"]["mutants_total"] > 0, f"twice: {out[:600]} {err[-600:]}"
# what is left is at most the empty directories the run that ended first could not remove, and the
# compile records kept for the next source-only run
left = [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(root, ".tmt-c-work")) for f in fs
        if os.path.basename(d) != "compiles" and f != ".gitignore"] + \
    [d for d, ds, _ in os.walk(os.path.join(root, ".tmt-c-work")) if os.path.basename(d).startswith("run.")]
assert left == [], left
print("[cli] S24 each command gets a TMPDIR of its own, and what a failing test leaves elsewhere is named.")

# A run that stops before judging mutants says why on stderr, with --quiet and a JSON report too
root = project("fails")
base = os.path.join(scratch, "tmp-fails")
os.makedirs(base)
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "echo the suite broke >&2; exit 1",
           "lib.c"], base)
rep = json.loads(res.stdout)
assert res.returncode == 1 and rep["evaluation"] == "baseline-failed", f"fails: {res.stdout[:800]}"
assert "error: the run stopped before judging mutants: baseline test suite failed" in res.stderr \
    and "the suite broke" in res.stderr, f"fails: {res.stderr[-800:]}"
# ... also when the copy check fails, with the end of the failing command's output
root = project("copy-fails")
write(os.path.join(root, "inc/cfg.h"), "#define CFG 1\n")
base = os.path.join(scratch, "tmp-copy-fails")
os.makedirs(base)
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet", "--source-only",
           "--build-cmd", "test -f inc/cfg.h || { echo cfg.h is missing >&2; exit 1; }; $CC -std=c11 main.c lib.c -o app",
           "--test-cmd", "./app", "--clone-exclude", "inc", "lib.c"], base)
assert res.returncode == 1 and "in the build copy (the build failed)" in res.stderr and \
    "Last output: cfg.h is missing" in res.stderr, f"copy fails: rc={res.returncode} {res.stderr[-800:]}"
# ... when every mutant is left undecided (the baseline left no trace: the tests ran no target code)
root = project("no-trace")
# an ignored mutant comes first: its reason is not the run's
write(os.path.join(root, "lib.c"), "int lib_lt(int x) {\n  return x < 3; // tmt:ignore probed elsewhere\n}\n" + LIB)
base = os.path.join(scratch, "tmp-no-trace")
os.makedirs(base)
res = run([tmtc, "analyze", "--dir", root, "--no-config", "--format", "json", "--quiet",
           "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "true", "lib.c"], base)
assert "probed elsewhere" not in res.stderr, f"no-trace: the ignore reason was given as the run's: {res.stderr[-600:]}"
assert res.returncode == 3 and "error: no mutant could be judged (" in res.stderr and "baseline trace incomplete" in res.stderr, \
    f"no trace: rc={res.returncode} {res.stderr[-800:]}"
# ... and for list
res = run([tmtc, "list", "--dir", os.path.join(scratch, "no-such-dir"), "--no-config", "--format", "json"], scratch)
assert res.returncode == 1 and "error: the run stopped before judging mutants: project dir not found" in res.stderr, \
    res.stderr[-800:]
print("[cli] S24 a run that stops early says why on stderr.")
