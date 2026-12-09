#!/usr/bin/env python3
"""PICT matrix for the compiler flags tmt-cc hands to libclang (verification/pict/cc_parse_flags.tsv).

tmt-cc used to pass libclang only an allowlist (-I, -D, -U, -std=, ...). Flags that change how a
source parses (-funsigned-char, -fms-extensions, -x, ...) were lost, so libclang could fail where
the real compiler succeeds. Now every flag goes to libclang except output, dependency, linker and
warning flags (and code generation flags, which go to the instrumented compile only). When libclang
reports errors with the full set (a flag only the real compiler knows), the source is scanned again
with the old allowlist and the result with fewer errors is kept.

Columns:
  Flag      unsigned_char        -funsigned-char; the source refuses to parse without it
            unknown_to_libclang  a flag libclang rejects (the real compiler, a wrapper, drops it)
            unknown_and_needed_worse / _equal
                                 that flag plus -funsigned-char, which the source needs: the
                                 narrow rescan has more (two #error) or as many (one) errors,
                                 so the full scan, with its one unknown-argument error, is kept
            warning_and_linker   -Werror -Wall -lm: never handed to libclang
            macro_value          -D NAME=VALUE with a separate value; the source needs it
            dependency           -MD -MF prog.d -MQ fake.o: never handed to libclang, fake.o is
                                 not an input
            compile_only         -g and a diagnostics flag: not handed to libclang
  Build     link (one command compiles and links) or compile (-c, then a separate link)
  Position  the flags before or after the source in the command
  ParseArg  none or --parse-arg -DTMT_EXTRA=1 (appended after the command's flags)

Usage: cli_cc_parse_flags.py <tmtc> <scratch dir> <pict tsv>
"""
import csv
import json
import os
import stat
import subprocess
import sys

tmtc, scratch, pict_tsv = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]
UNKNOWN = "-fbogus-tmt-parse-flag"
REAL_CC = os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if sys.platform == "darwin" else "cc")

# The "real compiler" drops the flag only it knows about; libclang still sees it via tmt-cc
WRAPPER = f"""#!/bin/sh
for a in "$@"; do
  shift
  [ "$a" = "{UNKNOWN}" ] || set -- "$@" "$a"
done
exec {REAL_CC} "$@"
"""

GUARDS = {
    "unsigned_char": "#ifndef __CHAR_UNSIGNED__\n#error \"needs -funsigned-char\"\n#endif\n",
    "macro_value": "#if !defined(TMT_VAL) || TMT_VAL != 3\n#error \"needs -D TMT_VAL=3\"\n#endif\n",
    "unknown_and_needed_worse": "#ifndef __CHAR_UNSIGNED__\n#error \"needs -funsigned-char\"\n#error \"still needs it\"\n#endif\n",
    "unknown_and_needed_equal": "#ifndef __CHAR_UNSIGNED__\n#error \"needs -funsigned-char\"\n#endif\n",
}
# The full scan is kept, so libclang's one complaint is the unknown argument
KEEPS_UNKNOWN_ERROR = {"unknown_and_needed_worse", "unknown_and_needed_equal"}
FLAGS = {
    "unsigned_char": ["-funsigned-char"],
    "unknown_to_libclang": [UNKNOWN],
    "unknown_and_needed_worse": [UNKNOWN, "-funsigned-char"],
    "unknown_and_needed_equal": [UNKNOWN, "-funsigned-char"],
    "warning_and_linker": ["-Werror", "-Wall", "-lm"],
    "macro_value": ["-D", "TMT_VAL=3"],
    "dependency": ["-MD", "-MF", "prog.d", "-MQ", "fake.o"],
    "compile_only": ["-g", "-fdiagnostics-color=never"],
}
EXPECT_PARSER = {
    "unsigned_char": ["-funsigned-char"],
    "unknown_and_needed_worse": [UNKNOWN, "-funsigned-char"],
    "unknown_and_needed_equal": [UNKNOWN, "-funsigned-char"],
    "macro_value": ["-D TMT_VAL=3"],
}
NEVER_PARSER = {
    "unknown_to_libclang": [UNKNOWN],
    "warning_and_linker": ["-Werror", "-Wall", "-lm"],
    "dependency": ["-MD", "-MF", "prog.d", "-MQ", "fake.o"],
    "compile_only": ["-g", "-fdiagnostics-color"],
}

BODY = "int at_least(int x, int k) {\n  return x >= k;\n}\n\nint main(void) {\n  return (at_least(4, 5) == 0 && at_least(5, 5) == 1 && at_least(6, 5) == 1) ? 0 : 1;\n}\n"


def shell_join(words):
    return " ".join(w if w and all(c.isalnum() or c in "-_=./" for c in w) else "'" + w + "'" for w in words)


with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert rows, "empty PICT table"

for idx, row in enumerate(rows):
    flag, build, pos, parse_arg = row["Flag"], row["Build"], row["Position"], row["ParseArg"]
    proj = os.path.join(scratch, f"row{idx}")
    os.makedirs(proj)
    with open(os.path.join(proj, "prog.c"), "w") as f:
        f.write(GUARDS.get(flag, "") + BODY)
    wrapper = os.path.join(proj, "realcc.sh")
    with open(wrapper, "w") as f:
        f.write(WRAPPER)
    os.chmod(wrapper, os.stat(wrapper).st_mode | stat.S_IXUSR)

    flags = FLAGS[flag]
    if build == "compile" and flag == "warning_and_linker":
        flags = [f for f in flags if f != "-lm"]  # clang -Werror rejects a linker input with -c
    out = ["-c", "prog.c", "-o", "prog.o"] if build == "compile" else ["prog.c", "-o", "app"]
    words = ["-std=c11"] + (flags + out if pos == "before" else out + flags)
    if build == "compile":
        link_flags = ["-lm"] if flag == "warning_and_linker" else []
        cmd = f"$CC {shell_join(words)} && $CC prog.o {shell_join(link_flags)} -o app"
    else:
        cmd = f"$CC {shell_join(words)}"

    args = [tmtc, "analyze", "--dir", proj, "--no-config", "--build-cmd", cmd, "--test-cmd", "./app",
            "--format", "json", "--quiet", "prog.c"]
    if parse_arg == "given":
        args += ["--parse-arg", "-DTMT_EXTRA=1"]
    env = dict(os.environ, TMT_REAL_CC=wrapper)
    res = subprocess.run(args, capture_output=True, text=True, timeout=300, env=env)
    ctx = f"row {idx} {row}: cmd={cmd!r} rc={res.returncode} stderr={res.stderr[-1500:]} stdout={res.stdout[:1500]}"
    assert res.returncode == 0, ctx
    rep = json.loads(res.stdout)
    scan = rep["scan"]
    total = rep["summary"]["mutants_total"]
    assert total >= 3 and rep["summary"]["killed"] == total, ctx
    assert rep["summary"]["probe_replays"] > 0, ctx
    if flag in KEEPS_UNKNOWN_ERROR:
        assert scan["parse_error_files"] == 1 and scan["parse_errors"] == 1, ctx
        assert len(scan["diagnostics"]) == 1 and UNKNOWN in scan["diagnostics"][0], ctx
    else:
        assert scan["parse_error_files"] == 0 and scan["diagnostics"] == [], ctx
    parser = scan["parser_args"]
    for want in EXPECT_PARSER.get(flag, []):
        assert want in parser, f"{ctx} expected {want!r} in parser args {parser!r}"
    words_seen = parser.split()
    for never in NEVER_PARSER.get(flag, []):
        assert all(not w.startswith(never) for w in words_seen), f"{ctx} {never!r} reached libclang: {parser!r}"
    assert "-std=c11" in words_seen, ctx
    if parse_arg == "given":
        assert words_seen[-1] == "-DTMT_EXTRA=1", f"{ctx} --parse-arg not last: {parser!r}"
    if flag == "dependency":
        assert os.path.exists(os.path.join(proj, "prog.d")), ctx
print(f"[cli] S20 compiler flags handed to libclang PICT matrix: {len(rows)}/{len(rows)} rows verified.")
