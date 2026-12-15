"""A selected header is scanned inside the translation unit that includes it."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys

tmtc, scratch, table = sys.argv[1:]
CC = "/usr/bin/clang" if sys.platform == "darwin" else "cc"
NEEDS = {
    "type": ("typedef unsigned owner_int;\n", "owner_int", "6"),
    "macro": ("#define LIMIT 6\n", "int", "LIMIT"),
    "nothing": ("", "int", "6"),
}


def check(root, row):
    root.mkdir()
    before, kind, limit = NEEDS[row["Needs"]]
    helper = "static int helper(void) { return 1; }\n"
    (root / "part.h").write_text(
        "#ifndef PART_H\n#define PART_H\n#ifndef OWNER\n#define STANDALONE 1\n#endif\n"
        f"static inline int hit({kind} x) {{\n  return x >= {limit};\n}}\n#endif\n")
    (root / "owner.c").write_text(
        "#define OWNER 1\n" + before + helper + '#include "part.h"\n' +
        "#ifndef REAL_BUILD\n#error only the compiler defines this\n#endif\n" * (row["Owner"] == "broken") +
        "static int owner_only(int y) { return y > 3; }\n"
        "int main(void) { return !(hit(6) && !hit(5) && helper() && owner_only(4)); }\n")
    # The driver adds a definition libclang never sees, so the owner fails to parse after the header
    driver = root / "driver.sh"
    driver.write_text('#!/bin/sh\nexec ' + CC + ' -DREAL_BUILD "$@"\n')
    driver.chmod(0o755)
    args = [tmtc, "analyze", "--no-config", "--dir", str(root), "--format", "json", "--lines", "part.h:7",
            "--build-cmd", "$CC -std=c11 owner.c -o app", "--test-cmd", "./app", "-j2"]
    if row["Mode"] == "source":
        args += ["--source-only"]
    if row["Prelude"] == "yes":
        # The earlier workaround: the owner's beginning passed by hand. It conflicts with the owner itself.
        (root / "prelude.h").write_text("#define OWNER 1\n" + before + helper)
        args += ["--parse-arg", "-include", "--parse-arg", "prelude.h"]
    env = dict(os.environ, TMT_REAL_CC=str(driver))
    result = subprocess.run(args, env=env, capture_output=True, text=True, timeout=120)
    report = json.loads(result.stdout)
    ctx = row, result.returncode, result.stderr, report
    assert report["evaluation"] == "complete", ctx
    findings = report["findings"]
    assert findings and all(f["file"] == "part.h" and f["line"] == 7 for f in findings), ctx
    boundary = [f for f in findings if f["rule"] == "comparison-boundary"]
    assert len(boundary) == 1 and boundary[0]["original"] == f"x >= {limit}", ctx
    assert boundary[0]["verdict"] == "killed", ctx
    standalone = row["Prelude"] == "yes" or (row["Owner"] == "broken" and row["Needs"] == "nothing")
    unavoidable = row["Owner"] == "broken" and not standalone
    # In a wrapped build the owner's own scan reports its error as well
    own = int(row["Mode"] == "wrapped" and (row["Owner"] == "broken" or row["Prelude"] == "yes"))
    assert report["scan"]["parse_errors"] == int(unavoidable) + own, ctx
    place = "inherits build arguments from owner.c" if standalone else "scans in translation unit owner.c"
    assert "part.h " + place in result.stderr, ctx


def broken_owner(root, header, *extra, before="", owner='#define OWNER 1\n'):
    """An owner whose unit has an error after the header. The header alone has none."""
    root.mkdir()
    (root / "part.h").write_text(header)
    (root / "owner.c").write_text(owner + before + '#include "part.h"\n#ifndef REAL_BUILD\n#error driver only\n#endif\n'
                                  "int main(void) { return !hit(6) || hit(5); }\n")
    driver = root / "driver.sh"
    driver.write_text('#!/bin/sh\nexec ' + CC + ' -DREAL_BUILD "$@"\n')
    driver.chmod(0o755)
    args = [tmtc, "analyze", "--no-config", "--dir", str(root), "--format", "json", "--source-only", *extra,
            "--build-cmd", "$CC owner.c -o app", "--test-cmd", "./app", "part.h"]
    result = subprocess.run(args, env=dict(os.environ, TMT_REAL_CC=str(driver)), capture_output=True, text=True, timeout=120)
    return result, json.loads(result.stdout)


def check_branches(root):
    """What the header offers alone is taken only when it is exactly what the build compiles."""
    hit = "static inline int hit(int x) { return x >= %s; }\n"
    for name, header, line in (
        # as many sites, but those of the branch the build leaves out
        ("swapped", "#ifdef OWNER\n" + hit % 6 + "#else\n" + hit % 9 + "#endif\n", 2),
        # the same site with another limit
        ("limit", "#ifdef OWNER\nenum { LIMIT = 6 };\n#else\nenum { LIMIT = 9 };\n#endif\n" + hit % "LIMIT", 6),
        # the same site, and another in text the build leaves out
        ("extra", hit % 6 + "#ifndef OWNER\nstatic inline int dead(int x) { return x >= 9; }\n#endif\n", 1),
    ):
        result, report = broken_owner(root.parent / f"{root.name}-{name}", header, "--rule", "comparison-boundary")
        ctx = name, result.stderr, report
        assert [(f["line"], f["verdict"]) for f in report["findings"]] == [(line, "killed")], ctx
        assert "scans in translation unit owner.c" in result.stderr, ctx
    # The same comparison, but the build's volatile operand allows no margin mutant
    result, report = broken_owner(root.parent / f"{root.name}-volatile", "#ifndef QUAL\n#define QUAL\n#endif\n"
                                  "static inline int hit_n(int x, QUAL int n) { return x >= n; }\n" + hit % 6,
                                  "--rule", "comparison-margin", owner="#define QUAL volatile\n")
    assert "scans in translation unit owner.c" in result.stderr, (result.stderr, report)
    assert all(f["line"] != 4 for f in report["findings"]), report
    # The unit stops before it reaches the header: only the header alone is left to read
    result, report = broken_owner(root, hit % 6, "--rule", "comparison-boundary",
                                  before="#ifndef REAL_BUILD\n#include <no/such/header.h>\n#endif\n")
    assert [f["verdict"] for f in report["findings"]] == ["killed"], (result.stderr, report)
    assert "inherits build arguments from owner.c" in result.stderr, result.stderr


def check_hidden(root):
    """On its own the header parses cleanly only because its code is left out: the unit is kept."""
    result, report = broken_owner(root, "#ifdef OWNER\nstatic inline int hit(int x) { return x >= 6; }\n#endif\n",
                                  "--fail-on-parse-error")
    assert report["findings"] and "scans in translation unit owner.c" in result.stderr, (result.stderr, report)
    assert result.returncode == 1 and report["scan"]["parse_errors"] == 1, (result.returncode, report)


with open(table) as cases:
    rows = list(csv.DictReader(cases, delimiter="\t"))
for i, row in enumerate(rows):
    check(Path(scratch).resolve() / str(i), row)
check_branches(Path(scratch).resolve() / "branches")
check_hidden(Path(scratch).resolve() / "hidden")
print(f"[cli] Headers scanned in their translation unit verified ({len(rows)} cases).")
