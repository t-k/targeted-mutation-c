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
BUILD = "$CC -c a.c -o a.o && $CC main.c a.o -o bin/app"
OLD = 1_600_000_000_123_456_789


def analyze(root, tmp, *extra, build=BUILD, test="./bin/app"):
    args = [tmtc, "analyze", "--dir", str(root), "--format", "json", "--build-cmd", build, "--test-cmd", test,
            *extra, "a.c"]
    result = subprocess.run(args, env=dict(os.environ, TMPDIR=str(tmp)), capture_output=True, text=True, timeout=120)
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
check_several(Path(scratch).resolve() / "several")
print(f"[cli] Replaced program notice and --restore-outputs verified ({len(rows)} cases).")
