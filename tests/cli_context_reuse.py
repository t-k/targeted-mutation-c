"""An incremental --source-only build reuses the recorded compile of an output it left alone."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys

tmtc, scratch, table = sys.argv[1:]
CC = os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if sys.platform == "darwin" else "cc")
REUSED = "compiled by an earlier build"


def project(root, output):
    root.mkdir()
    (root / "inc").mkdir()
    (root / "inc/settings.h").write_text("#define LIMIT 6\n")
    (root / "part.h").write_text("#include <settings.h>\nstatic inline int inside(int x) { return x >= LIMIT; }\n"
                                 "static inline int plain(int x) { return x >= 3; }\n")
    (root / "a.c").write_text('#include <settings.h>\n#include "part.h"\nint hit(int x) { return x >= LIMIT; }\n'
                              "int low(int x) { return x >= 3; }\nint in(int x) { return inside(x); }\nint pl(int x) { return plain(x); }\n")
    (root / "main.c").write_text("int hit(int), low(int), in(int), pl(int);\n"
                                 "int main(void) { return !(hit(6) && !hit(5) && low(3) && !low(2) && in(6) && !in(5) && pl(3) && !pl(2)); }\n")
    if output == "program":
        rules = "app: a.c main.c part.h\n\t$(CC) -Iinc a.c main.c -o app\n"
    else:
        name = " -o a.o" if output == "named" else ""
        rules = ("app: a.o main.o\n\t$(CC) a.o main.o -o app\n"
                 f"a.o: a.c part.h\n\t$(CC) -Iinc -c a.c{name}\n"
                 "main.o: main.c\n\t$(CC) -c main.c -o main.o\n")
    (root / "Makefile").write_text(rules)


def analyze(root, target, command="make app", env=None, *extra):
    args = [tmtc, "analyze", "--no-config", "--dir", str(root), "--source-only", "--format", "json",
            "--rule", "comparison-boundary", "--build-cmd", command, "--test-cmd", "./app", *extra, target]
    result = subprocess.run(args, env=env, capture_output=True, text=True, timeout=120)
    return result, json.loads(result.stdout)


def age(*paths):
    for path in paths:
        st = path.stat()
        os.utime(path, (st.st_atime - 10, st.st_mtime - 10))


def check(root, row):
    project(root, row["Output"])
    age(*(p for p in root.iterdir() if p.is_file()))
    subprocess.run(["git", "init", "-q"], cwd=root, check=True)
    target = "a.c" if row["Target"] == "source" else "part.h"
    first, full = analyze(root, target)
    assert first.returncode == 0 and full["scan"]["parse_errors"] == 0, (row, first)
    assert REUSED not in first.stderr, (row, first.stderr)
    status = subprocess.run(["git", "status", "--porcelain", "-uall"], cwd=root, capture_output=True, text=True).stdout
    assert ".tmt-c-work" not in status, status
    output = root / ("app" if row["Output"] == "program" else "a.o")
    change, command, env = row["Change"], "make app", dict(os.environ)
    if change == "sibling":
        (root / "main.c").write_text((root / "main.c").read_text() + "/* changed */\n")
    elif change == "rewritten":
        build = [CC, "-Iinc", "a.c"] + (["main.c"] if row["Output"] == "program" else ["-c"]) + ["-o", output.name]
        subprocess.run(build, cwd=root, check=True)
    elif change == "deleted":
        output.unlink()
    elif change == "command":
        command = "make  app"
    elif change == "compiler":
        driver = root.parent / (root.name + "-driver.sh")
        driver.write_text('#!/bin/sh\nexec ' + CC + ' "$@"\n')
        driver.chmod(0o755)
        env["TMT_REAL_CC"] = str(driver)
    again, report = analyze(root, target, command, env)
    ctx = row, again.returncode, again.stderr, report
    rebuilt = change == "deleted" or (change == "sibling" and row["Output"] == "program")
    if change in ("none", "sibling", "deleted"):
        assert again.returncode == 0 and report["scan"]["parse_errors"] == 0, ctx
        assert [f["id"] for f in report["findings"]] == [f["id"] for f in full["findings"]], ctx
        assert (REUSED in again.stderr) == (not rebuilt), ctx
        assert "no matching compile" not in again.stderr, ctx
    else:
        assert REUSED not in again.stderr and "no matching compile" in again.stderr, ctx
        assert "--fail-on-parse-error" in again.stderr and report["scan"]["parse_errors"] > 0, ctx


def check_configurations(root):
    """This build's compile wins over a recorded one, and several recorded ones are said to be ambiguous."""
    project(root, "named")
    (root / "a.c").write_text("#ifdef B\nint hit(int x) { return x >= 6; }\n#else\nint hit(int x) { return x >= 9; }\n#endif\n")
    (root / "main.c").write_text("int hit(int);\nint main(void) { return 0; }\n")
    (root / "Makefile").write_text(
        "include mode.mk\napp: a-$(MODE).o main.c\n\t$(CC) main.c a-$(MODE).o -o app\n"
        "a-$(MODE).o: a.c\n\t$(CC) -D$(MODE) -c a.c -o a-$(MODE).o\n")
    (root / "mode.mk").write_text("MODE = A\n")
    _, first = analyze(root, "a.c")
    assert [f["line"] for f in first["findings"]] == [4], first
    (root / "mode.mk").write_text("MODE = B\n")
    current, second = analyze(root, "a.c")
    assert [f["line"] for f in second["findings"]] == [2], (current.stderr, second)
    assert REUSED not in current.stderr and "different flags" not in current.stderr, current.stderr
    again, _ = analyze(root, "a.c")
    assert REUSED in again.stderr and "2 earlier compiles with different flags" in again.stderr, again.stderr


def check_unsafe_store(root):
    """A linked store is neither written through nor read, and a damaged record is ignored."""
    project(root, "named")
    outside = root.parent / "outside"
    outside.mkdir()
    (root / ".tmt-c-work").symlink_to(outside)
    first, report = analyze(root, "a.c")
    assert first.returncode == 0 and not list(outside.iterdir()), (first, list(outside.iterdir()))
    (root / ".tmt-c-work").unlink()
    (root / "a.o").unlink()
    analyze(root, "a.c")
    records = [p for p in (root / ".tmt-c-work").rglob("*") if p.is_file() and len(p.name) == 64]
    assert records, list((root / ".tmt-c-work").rglob("*"))
    assert all(p.parent.stat().st_mode & 0o077 == 0 for p in records)
    for record in records:
        record.write_bytes(record.read_bytes()[:40])
    again, report = analyze(root, "a.c")
    assert REUSED not in again.stderr and report["scan"]["parse_errors"] > 0, (again.stderr, report)


with open(table) as cases:
    rows = list(csv.DictReader(cases, delimiter="\t"))
for i, row in enumerate(rows):
    check(Path(scratch).resolve() / str(i), row)
check_configurations(Path(scratch).resolve() / "configurations")
check_unsafe_store(Path(scratch).resolve() / "unsafe")
print(f"[cli] Incremental compile records verified ({len(rows)} cases).")
