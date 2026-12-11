#!/usr/bin/env python3
"""Check that header analysis inherits the build arguments of an including C file."""

import csv
import json
from pathlib import Path
import subprocess
import sys

tmtc, scratch, table = sys.argv[1:]


def run_case(root, row):
    root.mkdir()
    for flavor, boundary in (("right", 6), ("wrong", 19)):
        include = root / (flavor + " includes")
        include.mkdir()
        (include / "settings.h").write_text(f"#define BOUNDARY {boundary}\n")
    (root / "sub").mkdir()
    # This earlier source includes a different header. Its include flags must not be selected.
    (root / "unrelated.h").write_text("#define UNRELATED 1\n")
    (root / "0.c").write_text('#include "unrelated.h"\nint unrelated(void) { return UNRELATED; }\n')
    (root / "bridge.h").write_text('#include "target.h"\n')
    (root / "target.h").write_text(
        "#include <settings.h>\n"
        "static inline int hit(int x) {\n"
        "  return x >= BOUNDARY;\n"
        "}\n"
    )
    owners = row["Owners"]
    # a.c wins when both commands include the header. A non-owner may still have include flags.
    (root / "a.c").write_text(
        '#include "bridge.h"\nint main(void) { return !hit(6) || hit(5); }\n'
        if owners != "unused" else "int main(void) { return 0; }\n"
    )
    (root / "z.c").write_text(
        '#include "target.h"\nint other(int x) { return hit(x); }\n'
        if owners == "multiple" else "int other(void) { return 0; }\n"
    )
    if row["Build"] == "link":
        if owners == "multiple":
            # Use a separate compile so each source can see a different settings.h.
            build = """$CC -I 'wrong includes' -c z.c -o z.o &&
                       $CC -I 'right includes' a.c z.o -o app"""
        else:
            build = """$CC -I 'right includes' -I 'wrong includes' z.c a.c -o app"""
    elif row["Build"] == "compile":
        build = """$CC -I 'wrong includes' -c z.c -o z.o &&
                   $CC -I 'right includes' -c a.c -o a.o && $CC z.o a.o -o app"""
    else:
        build = """cd sub &&
                   $CC -I '../wrong includes' -c ../z.c -o z.o & z=$!
                   (cd sub && $CC -I '../right includes' -c ../a.c -o a.o) & a=$!
                   wait "$z" && wait "$a" && $CC sub/z.o sub/a.o -o app"""
    build = ("$CC -I 'wrong includes' -c 0.c -o 0.o && (\n" + build + "\n)")
    build = build.replace("$CC ", "$CC -DBUILD_CHOICE=1 ")
    args = [tmtc, "analyze", "--dir", str(root), "--no-config", "--format", "json",
            "--build-cmd", build, "--test-cmd", "./app"]
    if row["Override"] == "present":
        # The parser's include path and macro override the build settings together.
        (root / "override includes").mkdir()
        (root / "override includes" / "settings.h").write_text(
            "#define BOUNDARY 6\n#define PARSER_OVERRIDE\n"
        )
        text = (root / "target.h").read_text().replace(
            "  return x >= BOUNDARY;",
            "#if defined(PARSER_OVERRIDE) && BUILD_CHOICE == 2\n  return x > BOUNDARY - 1;\n#else\n"
            "  return x >= BOUNDARY;\n#endif",
        )
        (root / "target.h").write_text(text)
        args += ["--parse-arg", "-I", "--parse-arg", "override includes",
                 "--parse-arg", "-UBUILD_CHOICE", "--parse-arg", "-DBUILD_CHOICE=2"]
    result = subprocess.run(args + ["target.h"], capture_output=True, text=True, timeout=120)
    report = json.loads(result.stdout)
    ctx = (row, result.returncode, result.stderr, report)
    if owners == "unused" and row["Override"] == "absent":
        assert result.returncode != 0 and "settings.h" in str(report), ctx
        assert "inherits build arguments from" not in result.stderr, ctx
        return
    assert result.returncode in (0, 2) and report["evaluation"] == "complete", ctx
    assert report["summary"]["mutants_total"] > 0, ctx
    findings = report["findings"]
    assert findings and all(m["file"] == "target.h" for m in findings), ctx
    if row["Override"] == "present":
        assert all(m["original"] == "x > BOUNDARY - 1" for m in findings), ctx
    elif owners != "unused":
        assert report["summary"]["killed"] > 0, ctx
    if owners != "unused":
        assert "target.h inherits build arguments from a.c" in result.stderr, ctx
        assert "right includes" in result.stderr, ctx
        assert "wrong includes" not in result.stderr or row["Build"] == "link", ctx
        if row["Override"] == "present":
            assert "override includes" in result.stderr and "-DBUILD_CHOICE=2" in result.stderr, ctx
    else:
        assert "inherits build arguments from" not in result.stderr, ctx


def check_reused_workdir(root):
    root.mkdir()
    (root / "inc").mkdir()
    (root / "inc" / "settings.h").write_text("#define BOUNDARY 6\n")
    (root / "target.h").write_text(
        "#include <settings.h>\nstatic inline int hit(int x) { return x >= BOUNDARY; }\n"
    )
    (root / "a.c").write_text(
        '#include "target.h"\nint main(void) { return !hit(6) || hit(5); }\n'
    )
    args = [tmtc, "analyze", "--dir", str(root), "--work-dir", str(root.parent / "kept"),
            "--no-config", "--format", "json", "--quiet", "--test-cmd", "./app", "target.h"]
    first = subprocess.run(args + ["--build-cmd", "$CC -Iinc a.c -o app"],
                           capture_output=True, text=True, timeout=120)
    assert json.loads(first.stdout)["evaluation"] == "complete", first
    assert "inherits build arguments from" not in first.stderr, first

    # The second build bypasses the wrapper, leaving an old record for a source that still includes
    # the header. The new run must use only records published for its own build.
    second = subprocess.run(args + ["--build-cmd", "cc -Iinc a.c -o app"],
                            capture_output=True, text=True, timeout=120)
    report = json.loads(second.stdout)
    assert report["evaluation"] == "baseline-failed" and "settings.h" in report["error"], second


def check_successful_compiles(root):
    root.mkdir()
    (root / "inc").mkdir()
    (root / "inc" / "settings.h").write_text("#define BOUNDARY 6\n")
    (root / "target.h").write_text(
        "#include <settings.h>\n#ifdef REJECT\n#error unsuccessful compile\n#endif\n"
        "static inline int hit(int x) { return x >= BOUNDARY; }\n"
    )
    (root / "nested").mkdir()
    (root / "alias.c").symlink_to("nested/real.c")
    for source, selected, includes in (
        ("a.c", "a.c", "-Iinc"),
        ("extensionless", "extensionless", "-Iinc"),
        ("env.c", "env.c", ""),
        ("alias.c", "nested/real.c", "-Iinc"),
    ):
        (root / selected).write_text(
            '#include "target.h"\nint main(void) { return !hit(6) || hit(5); }\n'
        )
        build = (f"if $CC -x c -DREJECT -Iinc {source} -o rejected >/dev/null 2>&1; then exit 19; fi; "
                 f"{'CPATH=inc ' if not includes else ''}$CC -x c {includes} {source} -o app")
        args = [tmtc, "analyze", "--dir", str(root), "--no-config", "--format", "json",
                "--build-cmd", build, "--test-cmd", "./app", "target.h"]
        result = subprocess.run(args, capture_output=True, text=True, timeout=120)
        report = json.loads(result.stdout)
        assert report["evaluation"] == "complete" and report["scan"]["parse_errors"] == 0, result
        assert f"target.h inherits build arguments from {selected}" in result.stderr, result
        assert "[-DREJECT]" not in result.stderr, result


with open(table, newline="") as matrix:
    rows = list(csv.DictReader(matrix, delimiter="\t"))
for index, row in enumerate(rows):
    run_case(Path(scratch).resolve() / str(index), row)
check_reused_workdir(Path(scratch).resolve() / "reuse")
check_successful_compiles(Path(scratch).resolve() / "successful")
print(f"[cli] Header build context PICT matrix ({len(rows)} cases)")
