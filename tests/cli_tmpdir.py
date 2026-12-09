#!/usr/bin/env python3
"""Each build and test command runs with a TMPDIR of its own, removed when it ends; what a failing
test leaves at a fixed path is named after the run; a run that stops early says why on stderr.

Usage: cli_tmpdir.py <tmtc> <scratch dir>
"""
import json
import os
import subprocess
import sys

tmtc, scratch = sys.argv[1], os.path.realpath(sys.argv[2])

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
print("[cli] S24 a run that stops early says why on stderr.")
