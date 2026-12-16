"""The baseline names the programs it replaces, and --restore-outputs puts them back."""
import csv
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

tmtc, scratch, table = sys.argv[1:]
CC = os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if sys.platform == "darwin" else "cc")
# Still read, but tmt-cc adds nothing through a symbolic link; a mode would not stop root
UNWRITABLE = 'mv "$TMT_OUTPUTS_LOG" outputs.log && ln -s "$PWD/outputs.log" "$TMT_OUTPUTS_LOG"'
BUILD = "$CC -c a.c -o a.o && $CC main.c a.o -o bin/app"
OLD = 1_600_000_000_123_456_789


def analyze(root, tmp, *extra, build=BUILD, test="./bin/app", env={}):
    args = [tmtc, "analyze", "--dir", str(root), "--format", "json", "--build-cmd", build, "--test-cmd", test,
            *extra, "a.c"]
    result = subprocess.run(args, env=dict(os.environ, TMPDIR=str(tmp), **env), capture_output=True, text=True, timeout=120)
    return result, json.loads(result.stdout) if result.stdout else None


def project(root):
    (root / "bin").mkdir(parents=True)
    tmp = root.parent / (root.name + "-tmp")
    tmp.mkdir()
    (root / "a.c").write_text("int hit(int x) { return x >= 6; }\n")
    (root / "main.c").write_text("int hit(int);\nint main(void) { return !(hit(6) && !hit(5)); }\n")
    return root / "bin/app", tmp


def plain_program(root, app):
    subprocess.run([CC, "main.c", "a.c", "-o", "bin/app"], cwd=root, check=True)
    app.chmod(0o750)
    os.utime(app, ns=(OLD, OLD))
    return app.read_bytes()


def check(root, row):
    app, tmp = project(root)
    (root / "tmt.toml").write_text("restore_outputs = true\n" if row["Option"] == "toml" else "")
    original = None
    if row["Existing"] == "program":
        original = plain_program(root, app)
    elif row["Existing"] == "instrumented":
        kept, _ = analyze(root, tmp, "--no-config", "--keep-instrumented-outputs")
        assert kept.returncode == 0 and app.exists(), kept
    extra = ["--restore-outputs"] if row["Option"] == "flag" else []
    test = "./bin/app"
    if row["After"] == "rewritten":
        # The test command itself installs another program over the output
        (root / "other").write_bytes(b"#!/bin/sh\nexit 0\n")
        extra += ["--report-only"]
        test += " && cp other bin/app.new && mv bin/app.new bin/app"
    if row["Baseline"] == "fail":
        test += " && false"
    result, report = analyze(root, tmp, *extra, test=test)
    ctx = row, result.returncode, result.stderr, report
    assert (result.returncode == 0) == (row["Baseline"] == "pass"), ctx
    replaced = "replaced 1 existing program" in result.stderr and "bin/app" in result.stderr
    assert replaced == (row["Existing"] == "program"), ctx
    if row["After"] == "rewritten" and row["Baseline"] == "pass":
        assert app.read_bytes() == b"#!/bin/sh\nexit 0\n", ctx
    elif row["After"] == "rewritten":
        assert app.read_bytes() == b"#!/bin/sh\nexit 0\n", ctx
    elif original and row["Option"] != "off":
        st = app.stat()
        assert app.read_bytes() == original and st.st_mode & 0o777 == 0o750, ctx
        assert st.st_mtime_ns // 1000 == OLD // 1000, (st.st_mtime_ns, ctx)
        assert subprocess.run([str(app)]).returncode == 0 and "restored 1 program" in result.stderr, ctx
    else:
        assert not app.exists() and "restored" not in result.stderr, ctx
    if replaced and row["Option"] == "off":
        assert "--restore-outputs" in result.stderr, ctx
    assert not (root / "a.o").exists() and sorted(p.name for p in (root / "bin").iterdir()) in ([], ["app"]), ctx
    assert not list(tmp.iterdir()), (list(tmp.iterdir()), ctx)


def check_edges(root):
    app, tmp = project(root)
    original = plain_program(root, app)
    both, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--keep-instrumented-outputs")
    assert both.returncode == 1 and "--keep-instrumented-outputs" in both.stderr, both
    assert app.read_bytes() == original
    quiet, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--quiet")
    assert quiet.returncode == 0 and app.read_bytes() == original, quiet
    assert "replaced" not in quiet.stderr and "restored" not in quiet.stderr, quiet
    # Two links of one output in a build: the program from before the run comes back, not the first link
    twice, _ = analyze(root, tmp, "--no-config", "--restore-outputs", build=BUILD + " && $CC main.c a.o -o bin/app")
    assert twice.returncode == 0 and app.read_bytes() == original, twice
    # A failed link leaves the program the user had
    failed, _ = analyze(root, tmp, "--no-config", "--restore-outputs", build=BUILD + " && exit 3")
    assert failed.returncode == 1 and app.read_bytes() == original, failed
    # The restored program is older than its sources, so the next plain build relinks it
    (root / "Makefile").write_text("bin/app: main.c a.o\n\t$(CC) main.c a.o -o bin/app\na.o: a.c\n\t$(CC) -c a.c -o a.o\n")
    make = subprocess.run(["make", "CC=" + CC], cwd=root, capture_output=True, text=True)
    assert make.returncode == 0 and "-o bin/app" in make.stdout, make
    # Source-only builds are not instrumented: nothing to say or to put back
    source, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--source-only")
    assert source.returncode == 0 and app.exists() and "replaced" not in source.stderr, source


def check_links(root):
    """Links that fail, or that write a program without instrumented code."""
    app, tmp = project(root)
    original = plain_program(root, app)
    (root / "gen.c").write_text("int main(void) { return 0; }\n")
    (root / "gen").write_bytes(original)
    (root / "gen").chmod(0o755)
    bad = "$CC -c a.c -o a.o && $CC -c gen.c -o gen.o && $CC gen.o -o gen && $CC -Wl,--no-such-option a.o -o bin/app"
    failed, _ = analyze(root, tmp, "--no-config", "--restore-outputs", build=bad)
    assert failed.returncode == 1 and app.read_bytes() == original, failed
    # (clang deletes the output of a failed link, other drivers leave it)
    assert "(gen" not in failed.stderr and "kept in" not in failed.stderr and not list(tmp.iterdir()), failed
    plain, _ = analyze(root, tmp, "--no-config", "--restore-outputs",
                       build="$CC -c gen.c -o gen.o && $CC gen.o -o gen && " + BUILD)
    assert plain.returncode == 0 and (root / "gen").exists(), plain
    assert "replaced 1 existing program (bin/app)" in plain.stderr and not list(tmp.iterdir()), plain
    undefined, _ = analyze(root, tmp, "--no-config", "--restore-outputs", build=BUILD + " && $CC a.o -o bin/app")
    assert undefined.returncode == 1 and app.read_bytes() == original and not list(tmp.iterdir()), undefined


def driver(root, body):
    """A compiler whose links of bin/app (or link) misbehave as body says."""
    path = root / "driver.sh"
    path.write_text(f'#!/bin/sh\nfor a in "$@"; do last=$out; out=$a; [ "$last" = -o ] && target=$a; done\n{body}\n'
                    f'exec {CC} "$@"\n')
    path.chmod(0o755)
    return dict(TMT_REAL_CC=str(path))


def check_cut_link(root, leaves, build=BUILD, stop="signal"):
    """The run is interrupted, or the build runs out of time, while the linker has deleted, or half written, the program."""
    app, tmp = project(root)
    original = plain_program(root, app)
    env = driver(root, f'case "$target" in bin/app) rm -f bin/app; {leaves}; touch started; sleep 30;; esac')
    args = [tmtc, "analyze", "--dir", str(root), "--no-config", "--restore-outputs", "--build-cmd", build,
            "--test-cmd", "true", *(["--build-timeout", "8"] if stop == "timeout" else []), "a.c"]
    run = subprocess.Popen(args, env=dict(os.environ, TMPDIR=str(tmp), **env), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.time() + 60
    while not (root / "started").exists() and run.poll() is None and time.time() < deadline:
        time.sleep(.02)
    assert (root / "started").exists(), run.poll()
    if stop == "signal":
        run.send_signal(signal.SIGINT)
    _, err = run.communicate(timeout=60)
    assert run.returncode == (130 if stop == "signal" else 1) and app.read_bytes() == original, (run.returncode, err)
    assert app.stat().st_mtime_ns // 1000 == OLD // 1000 and not list(tmp.iterdir()), (err, list(tmp.iterdir()))
    aside = [p.read_bytes() for p in (root / "bin").iterdir() if p.name.startswith(".tmtc-aside-")]
    assert len(aside) == (leaves != "true") and (leaves != "echo partial > bin/app" or aside == [b"partial\n"]), aside


def check_untouched(root, ending):
    """The build put another program there, and the link after it stopped before it wrote anything."""
    app, tmp = project(root)
    plain_program(root, app)
    (root / "other").write_text("#!/bin/sh\nexit 0\n")
    env = driver(root, f'case "$target" in bin/app) [ -f second ] && {{ touch started; {ending}; }}; touch second;; esac')
    args = [tmtc, "analyze", "--dir", str(root), "--no-config", "--restore-outputs", "--build-cmd",
            BUILD + " && cp other bin/new && mv bin/new bin/app && $CC main.c a.o -o bin/app", "--test-cmd", "true", "a.c"]
    run = subprocess.Popen(args, env=dict(os.environ, TMPDIR=str(tmp), **env), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.time() + 60
    while not (root / "started").exists() and run.poll() is None and time.time() < deadline:
        time.sleep(.02)
    assert (root / "started").exists(), run.poll()
    if "sleep" in ending:
        run.send_signal(signal.SIGINT)
    _, err = run.communicate(timeout=60)
    assert run.returncode == (130 if "sleep" in ending else 1), (run.returncode, err)
    assert app.read_text() == "#!/bin/sh\nexit 0\n" and not list(tmp.iterdir()), (app.read_bytes()[:40], err)


def check_driver(root):
    app, tmp = project(root)
    original = plain_program(root, app)
    # A link that fails after writing part of its output
    env = driver(root, 'case "$target" in bin/app) echo partial > bin/app; exit 1;; esac')
    partial, _ = analyze(root, tmp, "--no-config", "--restore-outputs", env=env)
    assert partial.returncode == 1 and app.read_bytes() == original and not list(tmp.iterdir()), partial
    aside = [p for p in (root / "bin").iterdir() if p != app]
    assert len(aside) == 1 and aside[0].read_bytes() == b"partial\n" and aside[0].name in partial.stderr, aside
    # The build then puts a program of its own there: that one stays
    (root / "other").write_text("#!/bin/sh\nexit 0\n")
    (root / "other").chmod(0o755)
    analyze(root, tmp, "--no-config", "--restore-outputs", "--report-only", env=env,
            build=BUILD + " || { cp other bin/new && mv bin/new bin/app; }")
    assert app.read_bytes() == (root / "other").read_bytes() and not list(tmp.iterdir()), app.read_bytes()[:40]
    app.unlink()
    original = plain_program(root, app)
    # A driver that writes through a link named as the output
    (root / "link").symlink_to("bin/app")
    env = driver(root, 'if [ "$target" = link ]; then '
                       'set -- $(printf "%s\\n" "$@" | sed "s,^link$,bin/app,"); fi')
    through, report = analyze(root, tmp, "--no-config", "--restore-outputs", env=env, build=BUILD.replace("-o bin/app", "-o link"))
    assert through.returncode == 0 and report["summary"]["killed"] > 0, (through, report)
    assert (root / "link").is_symlink() and app.read_bytes() == original, through
    assert not list(tmp.iterdir()), list(tmp.iterdir())
    # The same, when a first try deleted the program the link names
    env = driver(root, 'if [ "$target" = link ]; then [ -f second ] || { touch second; rm -f bin/app; exit 1; }; '
                       'set -- $(printf "%s\\n" "$@" | sed "s,^link$,bin/app,"); fi')
    again, _ = analyze(root, tmp, "--no-config", "--restore-outputs", env=env,
                       build=BUILD.replace("-o bin/app", "-o link") + " || $CC main.c a.o -o link")
    assert again.returncode == 0 and (root / "link").is_symlink() and app.read_bytes() == original, again
    assert not list(tmp.iterdir()), list(tmp.iterdir())
    # As many links as the system follows (Linux: 40, macOS: 32)
    chain = 31 if sys.platform == "darwin" else 39
    for k in range(chain):
        (root / f"hop{k}").symlink_to(f"hop{k + 1}" if k + 1 < chain else "bin/app")
    (root / "second").unlink()
    env = driver(root, 'if [ "$target" = hop0 ]; then [ -f second ] || { touch second; rm -f bin/app; exit 1; }; '
                       'set -- $(printf "%s\\n" "$@" | sed "s,^hop0$,bin/app,"); fi')
    far, _ = analyze(root, tmp, "--no-config", "--restore-outputs", env=env,
                     build=BUILD.replace("-o bin/app", "-o hop0") + " || $CC main.c a.o -o hop0")
    assert far.returncode == 0 and app.read_bytes() == original and not list(tmp.iterdir()), far
    # Half a record, left by a write that could not be undone, does not spoil the next one
    torn, _ = analyze(root, tmp, "--no-config", "--restore-outputs",
                      build=BUILD.replace(" && ", ' && printf "1\\t2\\t3" >> "$TMT_OUTPUTS_LOG" && ', 1))
    assert torn.returncode == 0 and app.read_bytes() == original and not list(tmp.iterdir()), torn
    # Cut where its path reads as that of another program, it says nothing about that one
    other = (root / "other").read_bytes()
    analyze(root, tmp, "--no-config", "--restore-outputs", "--report-only",
            build=BUILD + f' && printf "\\n0\\t0\\t0\\t0\\t0\\tB\\t{app.parent.stat().st_dev}\\t{app.parent.stat().st_ino}\\t{app}" >> "$TMT_OUTPUTS_LOG" && cp other bin/new && '
                          'mv bin/new bin/app && $CC main.c a.o -o bin/app2')
    assert app.read_bytes() == other and not list(tmp.iterdir()), app.read_bytes()[:40]
    app.unlink()
    original = plain_program(root, app)


def check_killed_outside(root):
    """Something else than tmtc stops the build, with the link in it."""
    app, tmp = project(root)
    original = plain_program(root, app)
    env = driver(root, 'case "$target" in bin/app) rm -f bin/app; echo partial > bin/app; kill -TERM 0; sleep 5;; esac')
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", env=env)
    assert result.returncode == 1 and app.read_bytes() == original and not list(tmp.iterdir()), result


def check_shell_killed(root):
    """Only the shell of the build is stopped from outside. The linker goes on, and writes the program later."""
    app, tmp = project(root)
    original = plain_program(root, app)
    (root / "other").write_text("linked late\n")
    env = driver(root, 'case "$target" in bin/app) kill -TERM $(cat shell); sleep 1; cp other bin/new; mv bin/new bin/app; touch late; exit 0;; esac')
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", env=env, build="echo $$ > shell; " + BUILD + "; true")
    time.sleep(1.5)
    assert result.returncode == 1 and not (root / "late").exists(), result
    assert app.read_bytes() == original and not list(tmp.iterdir()), result


HOLD = """import fcntl, os, time
log = open(os.environ["TMT_OUTPUTS_LOG"], "a")
fcntl.lockf(log, fcntl.LOCK_EX)
open("held", "w")
time.sleep(60)
"""


def check_replaced_after_link(root, when):
    """Another step puts an instrumented program of its own there after the linker ended, and before the command that ran it
    has: that one stays. tmt-cc is held there by a FIFO in place of the archive it reads, or before it can log anything."""
    app, tmp = project(root)
    original = plain_program(root, app)
    other = b"tmt-c-instrumented-tu of another program\n"
    (root / "other").write_bytes(other)
    (root / "hold.py").write_text(HOLD)
    hold = (f"{sys.executable} hold.py > /dev/null 2>&1 & while [ ! -f held ]; do sleep .02; done" if when == "unlogged"
            else "rm liba.a; mkfifo liba.a")
    env = driver(root, f'case "$target" in bin/app) {CC} "$@"; r=$?; {hold}; exit $r;; esac')
    ended = ('[ -f held ] && ! ls "$TMT_SAVED_OUTPUTS"/*.linking' if when == "unlogged"
             else "grep -q \"$(printf '\\tC\\t')\" \"$TMT_OUTPUTS_LOG\"")
    then = ": > liba.a; wait $!" if when == "goes on" else "touch started; sleep 60"
    build = ("$CC -c a.c -o a.o && ar rc liba.a a.o && { $CC main.c a.o liba.a -o bin/app & "
             f"until {ended}; do sleep .02; done > /dev/null 2>&1; kill -0 $! && cp other bin/new && mv bin/new bin/app && {{ {then}; }}; }}")
    run = subprocess.Popen([tmtc, "analyze", "--dir", str(root), "--no-config", "--restore-outputs", "--report-only", "--build-cmd", build,
                            "--test-cmd", "touch tested", "a.c"], env=dict(os.environ, TMPDIR=str(tmp), **env), stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
    try:
        if when != "goes on":
            deadline = time.time() + 60
            while not (root / "started").exists() and run.poll() is None and time.time() < deadline:
                time.sleep(.02)
            assert (root / "started").exists(), run.poll()
            run.send_signal(signal.SIGINT)
        _, err = run.communicate(timeout=60)
    finally:
        run.kill()
        run.wait()
    ctx = when, run.returncode, app.exists() and app.read_bytes()[:40], err
    assert (root / "tested").exists() if when == "goes on" else run.returncode == 130, ctx
    assert app.exists() and app.read_bytes() == other, ctx
    kept = [p for p in tmp.rglob("*") if p.is_file()]
    if when == "unlogged":
        assert len(kept) == 1 and kept[0].read_bytes() == original and kept[0].name in err, (kept, ctx)
    else:
        assert not kept, (kept, ctx)


def check_cut_after_plain_link(root):
    """A link without instrumented code went well, and the build is stopped before its command ended: what it made stays."""
    app, tmp = project(root)
    plain_program(root, app)
    subprocess.run([CC, "-DPLAIN", "-c", "a.c", "-o", "plain.o"], cwd=root, check=True)
    subprocess.run(["ar", "rc", "liba.a", "plain.o"], cwd=root, check=True)
    subprocess.run([CC, "-c", "main.c", "-o", "main.o"], cwd=root, check=True)
    env = driver(root, f'case "$target" in bin/app) {CC} "$@"; r=$?; rm liba.a; mkfifo liba.a; exit $r;; esac')
    build = ("$CC -c a.c -o a.o && { $CC main.o liba.a -o bin/app & "
             "until grep -q \"$(printf '\\tC\\t')\" \"$TMT_OUTPUTS_LOG\"; do sleep .02; done; touch started; sleep 60; }")
    before = app.stat().st_mtime_ns
    run = subprocess.Popen([tmtc, "analyze", "--dir", str(root), "--no-config", "--restore-outputs", "--build-cmd", build,
                            "--test-cmd", "true", "a.c"], env=dict(os.environ, TMPDIR=str(tmp), **env), stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
    deadline = time.time() + 60
    while not (root / "started").exists() and run.poll() is None and time.time() < deadline:
        time.sleep(.02)
    started = (root / "started").exists()
    run.send_signal(signal.SIGINT)
    _, err = run.communicate(timeout=60)
    assert started and run.returncode == 130 and app.stat().st_mtime_ns != before and not list(tmp.iterdir()), (run.returncode, err)


def check_many_sources(root):
    """One command that compiles many sources holds no descriptors for those it is done with."""
    app, tmp = project(root)
    more = [f"f{i}.c" for i in range(60)]
    for i, name in enumerate(more):
        (root / name).write_text(f"int f{i}(int x) {{ return x >= {i}; }}\n")
    for build in ("$CC -c a.c {0} && $CC main.c *.o -o bin/app", "$CC main.c a.c {0} -o bin/app"):
        result, report = analyze(root, tmp, "--no-config", *more, build="ulimit -n 40; " + build.format(" ".join(more)))
        assert result.returncode in (0, 3) and report["summary"]["sites"] == 61 and report["summary"]["killed"] > 0, (build, result)
        assert not app.exists() and not list(root.glob("*.o")), (build, result)


def check_odd_name(root):
    """A program, not an instrumented one, whose name cannot be logged is not linked over."""
    app, tmp = project(root)
    original = plain_program(root, app)
    odd = app.rename(root / "bin/my\tapp")
    build = BUILD.replace("bin/app", "'bin/my\tapp'")
    refused, _ = analyze(root, tmp, "--no-config", "--restore-outputs", build=build)
    assert refused.returncode == 1 and "not linking over it" in refused.stderr and odd.read_bytes() == original, refused
    plain, _ = analyze(root, tmp, "--no-config", build=build, test="./bin/my*app")
    assert plain.returncode == 0, plain


def check_staged(root):
    """Without a program there before: an output moved into a new directory at its old path is left as well."""
    app, tmp = project(root)
    result, _ = analyze(root, tmp, "--no-config", "--report-only",
                        test="./bin/app && mv bin old && mkdir bin && mv old/app bin/app")
    assert app.exists() and "still instrumented (bin/app)" in result.stderr, result


def check_moved_directory(root, swap):
    """Another directory, or a link to one, stands where the program was: nothing is written there."""
    app, tmp = project(root)
    original = plain_program(root, app)
    outside = root.parent / (root.name + "-outside")
    outside.mkdir()
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--report-only",
                        test=f"./bin/app && mv bin old-bin && " + swap.format(outside=outside))
    assert not list(outside.iterdir()) and not list((root / "bin").iterdir()), result
    kept = [p for p in tmp.rglob("*") if p.is_file()]
    assert len(kept) == 1 and kept[0].read_bytes() == original and str(kept[0].parent) in result.stderr, (kept, result)


def check_unreadable_directory(root):
    """A directory that can be searched and written, but not listed, is cleaned up as any other."""
    app, tmp = project(root)
    original = plain_program(root, app)
    for options, left in ((), None), (("--restore-outputs",), original):
        (root / "bin").chmod(0o300)
        result, _ = analyze(root, tmp, "--no-config", *options)
        (root / "bin").chmod(0o700)
        assert (app.read_bytes() if app.exists() else None) == left and len(list((root / "bin").iterdir())) == bool(left), result
        original = plain_program(root, app)


def check_unlogged(root, build, test="./bin/app"):
    """The end of a link could not be logged, and it fails: who wrote what stands there is not known.
    That stays, the program another step put there too, and so does the copy."""
    app, tmp = project(root)
    original = plain_program(root, app)
    other = b"another program\n"
    (root / "other").write_bytes(other)
    env = driver(root, f'case "$target" in bin/app) {CC} "$@"; r=$?; {UNWRITABLE}; exit $r;; esac')
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--report-only", env=env, build=build, test=test)
    kept = [p for p in tmp.rglob("*") if p.is_file()]
    assert (app.read_bytes() == other) == ("other" in build + test) and len(kept) == 1 and kept[0].read_bytes() == original, (kept, result)
    assert kept[0].name in result.stderr, result


def check_unlogged_then_stopped(root, same):
    """The same, and then a later step of the build runs out of time, or its second try after a stale object was removed."""
    app, tmp = project(root)
    kept, _ = analyze(root, tmp, "--no-config", "--keep-instrumented-outputs")
    assert kept.returncode == 0 and (root / "a.o").exists(), kept
    app.unlink()
    original = plain_program(root, app)
    other = b"another program\n"
    (root / "other").write_bytes(other)
    env = driver(root, f'case "$target" in bin/app) {CC} "$@"; r=$?; {UNWRITABLE}; exit $r;; esac')
    late = (f"$CC -c a.c -o a.o; $CC main.c a.o -o bin/app || {{ {REPLACE}; sleep 60; }}" if same else
            "if [ -f tried ]; then sleep 60; fi; touch tried; [ -f a.o ] || $CC -c a.c -o a.o; $CC main.c a.o -o tool; "
             f"$CC main.c a.c -o bin/app || {{ {REPLACE}; }}")
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--build-timeout", "8", env=env, build=late)
    assert result.returncode == 1 and ("retrying the build once" in result.stderr) != same, result
    saved = [p for p in tmp.rglob("*") if p.is_file() and p.read_bytes() == original]
    assert app.read_bytes() == other and len(saved) == 1 and saved[0].name in result.stderr, (saved, result)


def check_unlogged_then_cut(root):
    """The end of a first link could not be logged; a second one is stopped before it writes anything."""
    app, tmp = project(root)
    original = plain_program(root, app)
    env = driver(root, f'case "$target" in bin/app) [ -f second ] && {{ touch started; sleep 30; }}; touch second; echo partial > bin/app; '
                       f'{UNWRITABLE}; exit 1;; esac')
    build = BUILD + ' || { rm "$TMT_OUTPUTS_LOG"; mv outputs.log "$TMT_OUTPUTS_LOG"; $CC main.c a.o -o bin/app; }'
    run = subprocess.Popen([tmtc, "analyze", "--dir", str(root), "--no-config", "--restore-outputs", "--build-cmd", build,
                            "--test-cmd", "true", "a.c"], env=dict(os.environ, TMPDIR=str(tmp), **env), stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
    deadline = time.time() + 60
    while not (root / "started").exists() and run.poll() is None and time.time() < deadline:
        time.sleep(.02)
    assert (root / "started").exists(), run.poll()
    run.send_signal(signal.SIGINT)
    _, err = run.communicate(timeout=60)
    assert run.returncode == 130, (run.returncode, err)
    saved = [p for p in tmp.rglob("*") if p.is_file() and p.read_bytes() == original]
    assert app.read_bytes() == b"partial\n" and len(saved) == 1 and saved[0].name in err, (saved, err)


def check_other_directory(root):
    """The program was moved into a new directory at the old path: that is another place, left as it is."""
    app, tmp = project(root)
    original = plain_program(root, app)
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--report-only",
                        test="./bin/app && mv bin old && mkdir bin && mv old/app bin/app")
    saved = [p for p in tmp.rglob("*") if p.is_file()]
    assert app.exists() and "still instrumented (bin/app)" in result.stderr, result
    assert len(saved) == 1 and saved[0].read_bytes() == original and saved[0].name in result.stderr, (saved, result)


def check_unremovable(root):
    """When the instrumented program cannot be removed, the saved one is kept and named."""
    app, tmp = project(root)
    original = plain_program(root, app)
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", "--report-only", test="./bin/app && chmod 0500 bin")
    (root / "bin").chmod(0o700)
    if os.geteuid() == 0:
        return  # a mode does not stop root
    kept = [p for p in tmp.rglob("*") if p.is_file()]
    assert len(kept) == 1 and kept[0].read_bytes() == original and kept[0].name in result.stderr, (kept, result)


def check_unrecorded(root):
    """A link that cannot be logged, and so could not be undone, is refused."""
    app, tmp = project(root)
    original = plain_program(root, app)
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", build=UNWRITABLE + '; ' + BUILD)
    assert result.returncode == 1 and "not linking over it" in result.stderr, result
    assert app.read_bytes() == original and app.stat().st_mtime_ns // 1000 == OLD // 1000, result


def check_interrupt(root):
    app, tmp = project(root)
    original = plain_program(root, app)
    args = [tmtc, "analyze", "--dir", str(root), "--no-config", "--restore-outputs", "--build-cmd", BUILD,
            "--test-cmd", "touch started; sleep 30", "a.c"]
    run = subprocess.Popen(args, env=dict(os.environ, TMPDIR=str(tmp)), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.time() + 60
    while not (root / "started").exists() and run.poll() is None and time.time() < deadline:
        time.sleep(.02)
    run.send_signal(signal.SIGINT)
    _, err = run.communicate(timeout=60)
    assert run.returncode == 130 and app.read_bytes() == original, (run.returncode, err)


def check_several(root):
    """Two programs, and one linked through a symbolic link (some linkers replace the link, others write
    through it): what the link names has its own contents again either way."""
    app, tmp = project(root)
    original = plain_program(root, app)
    for name in ("two", "tool"):
        (root / "bin" / name).write_bytes(original)
        (root / "bin" / name).chmod(0o755)
    (root / "link").symlink_to("bin/tool")
    link = " && $CC main.c a.o -o "
    result, _ = analyze(root, tmp, "--no-config", "--restore-outputs", build=BUILD + link + "bin/two" + link + "link",
                        test="./bin/app && ./bin/two && ./link")
    assert result.returncode == 0 and "existing programs (bin/app, bin/two" in result.stderr, result
    for name in ("app", "two", "tool"):
        assert (root / "bin" / name).read_bytes() == original, (name, result)


with open(table) as cases:
    rows = list(csv.DictReader(cases, delimiter="\t"))
for i, row in enumerate(rows):
    check(Path(scratch).resolve() / str(i), row)
check_edges(Path(scratch).resolve() / "edges")
check_links(Path(scratch).resolve() / "links")
check_interrupt(Path(scratch).resolve() / "interrupt")
check_cut_link(Path(scratch).resolve() / "deleted", "true")
check_cut_link(Path(scratch).resolve() / "half", "echo partial > bin/app")
check_cut_link(Path(scratch).resolve() / "linked", CC + ' "$@"')
# A build that says it went well when it is stopped did not
for stop in "signal", "timeout":
    check_cut_link(Path(scratch).resolve() / f"trapped-{stop}", "echo partial > bin/app", stop=stop,
                   build=f"trap 'exit 0' TERM; ({BUILD}) & wait")
# The first link deletes the program, or leaves an empty file, and fails. The build's second try is cut
for name, left in ("retried", ":"), ("retried-empty", ": > bin/app"):
    check_cut_link(Path(scratch).resolve() / name, f'[ -f second ] || {{ touch second; {left}; exit 1; }}; {CC} "$@"',
                   build=BUILD + " || $CC main.c a.o -o bin/app")
check_untouched(Path(scratch).resolve() / "untouched-cut", "sleep 30")
check_untouched(Path(scratch).resolve() / "untouched-fail", "exit 1")
check_driver(Path(scratch).resolve() / "driver")
check_moved_directory(Path(scratch).resolve() / "moved-link", "ln -s {outside} bin")
check_moved_directory(Path(scratch).resolve() / "moved-dir", "mkdir bin")
check_unreadable_directory(Path(scratch).resolve() / "unreadable")
REPLACE = "cp other bin/new && mv bin/new bin/app"
check_unlogged(Path(scratch).resolve() / "unlogged", BUILD)
check_unlogged(Path(scratch).resolve() / "unlogged-fallback", f"{BUILD} || {{ {REPLACE}; false; }}")
check_unlogged(Path(scratch).resolve() / "unlogged-replaced", BUILD + " || true", REPLACE)
check_unlogged_then_stopped(Path(scratch).resolve() / "unlogged-stopped", False)
check_unlogged_then_stopped(Path(scratch).resolve() / "unlogged-stopped-same", True)
check_killed_outside(Path(scratch).resolve() / "killed-outside")
check_shell_killed(Path(scratch).resolve() / "shell-killed")
check_cut_after_plain_link(Path(scratch).resolve() / "cut-after-plain-link")
for when in "logged", "unlogged", "goes on":
    check_replaced_after_link(Path(scratch).resolve() / ("replaced-" + when.replace(" ", "-")), when)
check_many_sources(Path(scratch).resolve() / "many-sources")
check_odd_name(Path(scratch).resolve() / "odd-name")
check_staged(Path(scratch).resolve() / "staged")
check_unlogged_then_cut(Path(scratch).resolve() / "unlogged-cut")
check_other_directory(Path(scratch).resolve() / "other-directory")
check_unremovable(Path(scratch).resolve() / "unremovable")
check_unrecorded(Path(scratch).resolve() / "unrecorded")
check_several(Path(scratch).resolve() / "several")
print(f"[cli] Replaced program notice and --restore-outputs verified ({len(rows)} cases).")
