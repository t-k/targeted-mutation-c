#!/usr/bin/env python3
"""Exercise included fragments, memcpy length changes, and stale Make outputs."""

import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1]).resolve()
table = Path(__file__).resolve().parents[1] / "verification/pict/release_regressions.tsv"


def invoke(root, mode, target, rule, build, *options, test="./app"):
    args = ["list"] if mode == "list" else [
        "analyze", "--build-cmd", build, "--test-cmd", test,
    ]
    args += ["--source-only" if mode == "source" else "--full",
             "--no-config", "--format", "json", "--fail-on-parse-error",
             "--lines", target, "--rule", rule, *options]
    proc = subprocess.run([binary, *args], cwd=root, capture_output=True, text=True, timeout=90)
    return proc, json.loads(proc.stdout)


def check_inc(root, row):
    case, mode = row["Case"], row["Mode"]
    prefix = "typedef int number;\n#define USE_FRAGMENT 1\n"
    if case == "fallback":
        (root / "part.inc").write_text("int hit(int x) { return x >= 6; }\n")
        app = '#if 0\n#include "part.inc"\n#endif\nint main(void) { return 0; }\n'
        test = '$TMT_REAL_CC -x c part.inc -x none driver.o -o probe && ./probe'
        (root / "driver.c").write_text(
        'int hit(int); const volatile char marker[] = "tmt-c-instrumented-tu:00000001";\n'
        "int main(void) { return marker[0] != 't' || !hit(6) || hit(5); }\n"
    )
        build = '$CC -c driver.c -o driver.o && $CC a.c -o app'
    elif case == "body":
        (root / "part.inc").write_text("number limit = 6;\nreturn x >= limit;\n" + "/* end */\n")
        app = prefix + 'int hit(number x) {\n#include "part.inc"\n}\n'
        app += "int main(void) { return !hit(6) || hit(5); }\n"
        build, test = '$CC a.c -o app', './app'
    else:
        (root / "part.inc").write_text("#ifdef USE_FRAGMENT\nstatic int hit(number x) { return x >= 6; }\n#endif\n")
        app = prefix + '#include "part.inc"\nint main(void) { return !hit(6) || hit(5); }\n'
        build, test = '$CC a.c -o app', './app'
    (root / "a.c").write_text(app)
    if row["Owners"] == "two":
        (root / "z.c").write_text(prefix.replace("int number", "long number") +
                                   '#include "part.inc"\nint other(void) { return hit(7); }\n'
                                   if case == "prefix" else prefix +
                                   'int other(number x) {\n#include "part.inc"\n}\n')
        build = '$CC z.c a.c -o app'
    line = 1 if case == "fallback" else 2
    if case == "fallback" and mode != "list":
        # The unowned fragment is still scanned and replayed from its own syntax.
        test = f'{os.environ.get("TMT_REAL_CC", "cc")} -x c part.inc -x none driver.o -o probe && ./probe'
    proc, report = invoke(root, mode, f"part.inc:{line}", "comparison-boundary", build, test=test)
    ctx = row, proc, report
    assert proc.returncode == 0, ctx
    findings = report["findings"]
    assert len(findings) == 1 and findings[0]["file"] == "part.inc" and findings[0]["line"] == line, ctx
    assert findings[0]["fn"] == "hit", ctx
    if mode != "list":
        assert report["summary"]["killed"] == 1, ctx
    if case != "fallback":
        assert "a.c" in proc.stderr and "translation unit" in proc.stderr, ctx


def check_fragment_statement(root):
    (root / "part.inc").write_text("x++;\n")
    (root / "owner.c").write_text('int main(void) {\nint x = 0;\n#include "part.inc"\nreturn x != 1;\n}\n')
    proc, report = invoke(root, "wrapped", "part.inc:1", "statement-remove", "$CC owner.c -o app")
    assert proc.returncode == 0 and report["summary"]["killed"] == 1, (proc, report)


def check_memcpy(root, row):
    kind, mode = row["Case"], row["Mode"]
    expression = "len.value++" if kind == "effect" else "0" if kind == "zero" else "len.value"
    call = {"direct": "(memcpy)", "indirect": "via_ptr", "wrapper": "COPY"}.get(kind, "memcpy")
    ptr = "void *(*via_ptr)(void *, const void *, size_t) = memcpy;" if kind == "indirect" else ""
    ret = "return 0;" if kind == "zero" else "return copy(0) || copy(2);"
    advance = 1 if kind == "effect" else 0
    (root / "copy.c").write_text(f"""#include <string.h>
#define COPY(d, s, n) memcpy(d, s, n)
int copy(size_t size) {{
  struct {{ size_t value; }} len = {{size}};
  char dst[3] = {{'x', 'x', 'x'}};
  {ptr}
  {call}(dst, "ab", {expression});
  if (len.value != size + {advance}) return 2;
  if (size == 0) return dst[0] != 'x';
  return dst[1] != 'b';
}}
int main(void) {{ {ret} }}
""")
    proc, report = invoke(root, mode, "copy.c:7", "memcpy-length", "$CC copy.c -o app")
    ctx = row, proc, report
    assert proc.returncode == 0, ctx
    if kind in ("indirect", "wrapper", "zero"):
        assert report["summary"]["mutants_total"] == 0, ctx
    else:
        assert len(report["findings"]) == 1, ctx
        finding, = report["findings"]
        assert finding["original"] == expression and finding["replacement"].count(expression) == 1, ctx
        if mode != "list":
            assert report["summary"]["killed"] == 1, ctx
        # Run the same emitted replacement against zero and a side-effect counter explicitly.
        save = root / "copy.c"
        save.write_text(save.read_text().replace(f'"ab", {expression}', f'"ab", {finding["replacement"]}')
                        .replace("return copy(0) || copy(2);", "return copy(0) || copy(2) != 1;"))
        subprocess.run([os.environ.get("TMT_REAL_CC", "cc"), "-std=c11", "-pedantic-errors",
                        "copy.c", "-o", "check"], cwd=root, check=True)
        subprocess.run(["./check"], cwd=root, check=True)


def check_stale(root):
    (root / "target.c").write_text("int hit(int x) { return x >= 6; }\n")
    (root / "driver.c").write_text(
        'int hit(int); const volatile char marker[] = "tmt-c-instrumented-tu:00000001";\n'
        "int main(void) { return marker[0] != 't' || !hit(6) || hit(5); }\n"
    )
    (root / "Makefile").write_text(
        "app: driver.o target.o\n\t$(CC) driver.o target.o -o app.tmp && mv app.tmp app && date +%s >> links\n"
        ".LOW_RESOLUTION_TIME: app\n"
    )
    opts = ("--timeout", "1",)
    def run(*extra, test="./app"):
        return invoke(root, "wrapped", "target.c:1", "comparison-boundary", "make app",
                      *opts, *extra, test=test)

    p, first = run("--keep-instrumented-outputs", test="./app || sleep 20")
    assert first["summary"]["timed_out"] == 1, (p, first)
    # Make must relink with the old object, without recompiling it.
    (root / "app").unlink()
    p, kept = run("--allow-concurrent-runs")
    assert (root / "target.o").is_file() and "retrying" not in p.stderr, (p, kept)
    (root / "app").unlink(missing_ok=True)
    before = (root / "driver.o").stat().st_mtime_ns
    p, fixed = run("--fail-on-empty")
    assert p.returncode == 0 and fixed["summary"]["killed"] == 1, (p, fixed)
    assert "retrying" in p.stderr and (root / "driver.o").stat().st_mtime_ns == before, p
    assert not (root / "target.o").exists(), p
    first_link, retry_link = map(int, (root / "links").read_text().splitlines()[-2:])
    assert first_link < retry_link, (first_link, retry_link, p)


def check_current_relocatable(root):
    (root / "lib.c").write_text("int hit(int x) { return x >= 6; }\n")
    (root / "main.c").write_text("int hit(int); int main(void) { return hit(5) || !hit(6); }\n")
    proc, report = invoke(root, "wrapped", "lib.c:1", "comparison-boundary",
                          "$CC -c lib.c -o lib.o && $CC -r lib.o -o combined.o && $CC main.c combined.o -o app")
    assert proc.returncode == 0 and report["summary"]["killed"] == 1, (proc, report)
    assert "retrying" not in proc.stderr, proc


def check_case_label(root):
    (root / "part.inc").write_text("case 1 < 2: return 1;\n")
    (root / "owner.c").write_text('int main(void) {\nswitch (0) {\n#include "part.inc"\n'
                                   'default: return 0;\n}\n}\n')
    proc, report = invoke(root, "wrapped", "part.inc:1", "comparison-boundary", "$CC owner.c -o app")
    assert proc.returncode == 0 and report["summary"]["mutants_total"] == 0, (proc, report)


with tempfile.TemporaryDirectory(prefix="tmt-release-") as scratch:
    base = Path(scratch)
    with table.open(newline="") as f:
        for index, row in enumerate(csv.DictReader(f, delimiter="\t")):
            directory = base / str(index)
            directory.mkdir()
            (check_inc if row["Feature"] == "inc" else check_memcpy)(directory, row)
    for check in (check_fragment_statement, check_case_label, check_current_relocatable, check_stale):
        directory = base / check.__name__
        directory.mkdir()
        check(directory)

print("[cli] Release regression cases passed.")
