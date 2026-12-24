#!/usr/bin/env python3
"""PICT matrix for the compiler flags tmt-cc hands to libclang (verification/pict/cc_parse_flags.tsv).

tmt-cc used to pass libclang only an allowlist (-I, -D, -U, -std=, ...). Flags that change how a
source parses (-funsigned-char, -fms-extensions, -x, ...) were lost, so libclang could fail where
the real compiler succeeds. Now every flag goes to libclang except output, dependency, linker and
warning flags (and code generation flags, which go to the instrumented compile only). When libclang
reports errors with the full set, the source is scanned again without the flags libclang named as
unknown, then with the old allowlist, and the result with the fewest errors is kept.

Columns:
  Flag      unsigned_char        -funsigned-char; the source refuses to parse without it
            unknown_to_libclang  a flag libclang rejects (the real compiler, a wrapper, drops it)
            unknown_and_needed   that flag plus -funsigned-char, which the source needs: only the
                                 unknown flag is dropped
            unknown_with_optimize
                                 that flag plus -O2; the source needs __OPTIMIZE__, which the old
                                 allowlist would have lost
            confusing            -ffast-math, which libclang accepts but which makes the source
                                 refuse to parse (the real compiler, a wrapper, drops it): the
                                 allowlist rescan wins
            confusing_and_needed_worse / _equal
                                 that flag plus -funsigned-char, which the source needs: the
                                 allowlist rescan has more (two #error) or as many (one) errors,
                                 so the full scan, with its one error, is kept
            many_unknown_with_optimize
                                 five flags libclang rejects plus -O2: more than the four
                                 diagnostics a scan keeps, so they are dropped in rounds
            unknown_as_value     -I followed by a directory spelled like the unknown flag, the
                                 flag itself, and -O2: only the flag is dropped, not the value
            error_text_in_source -ffast-math and -DKEEP; under both the source has
                                 #error unknown argument: '-DKEEP', which is not a driver
                                 diagnostic, so -DKEEP stays
            xarch_macro          -arch <host> -Xarch_<host> -DTMT_VAL=3 (macOS clang only)
            resource_dir         -resource-dir <dir>, a flag whose value is a separate argument
                                 (clang only)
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
import platform
import stat
import subprocess
import sys

tmtc, scratch, pict_tsv = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]
UNKNOWN = "-fbogus-tmt-parse-flag"
CONFUSING = "-ffast-math"
REAL_CC = os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if sys.platform == "darwin" else "cc")
IS_CLANG = "clang" in subprocess.run([REAL_CC, "--version"], capture_output=True, text=True).stdout
ARCH = platform.machine()
# The char flag the fixtures need must differ from the target's default: AArch64 Linux makes char
# unsigned, so there the flag is -fsigned-char and the guard is the other way round
_DEFAULT_UNSIGNED = "__CHAR_UNSIGNED__" in subprocess.run(REAL_CC + " -dM -E -x c /dev/null", shell=True,
                                                           capture_output=True, text=True).stdout
CHAR_FLAG = "-fsigned-char" if _DEFAULT_UNSIGNED else "-funsigned-char"
CHAR_GUARD = "#ifdef __CHAR_UNSIGNED__" if _DEFAULT_UNSIGNED else "#ifndef __CHAR_UNSIGNED__"

# The "real compiler" drops the flags only it is meant to see (not the value of -I); libclang
# still sees them via tmt-cc
WRAPPER = f"""#!/bin/sh
prev=
for a in "$@"; do
  shift
  case "$prev:$a" in
    -I:*) set -- "$@" "$a" ;;
    *:{UNKNOWN}*|*:{CONFUSING}) ;;
    *) set -- "$@" "$a" ;;
  esac
  prev=$a
done
exec {REAL_CC} "$@"
"""
RESOURCE_DIR = (subprocess.run([REAL_CC, "-print-resource-dir"], capture_output=True, text=True).stdout.strip()
                if IS_CLANG else "")
UNSUPPORTED = {
    "xarch_macro": None if sys.platform == "darwin" and IS_CLANG else "needs Apple clang (-arch)",
    "resource_dir": None if RESOURCE_DIR else "needs clang (-resource-dir)",
}

GUARDS = {
    "unsigned_char": CHAR_GUARD + "\n#error \"needs -funsigned-char\"\n#endif\n",
    "macro_value": "#if !defined(TMT_VAL) || TMT_VAL != 3\n#error \"needs -D TMT_VAL=3\"\n#endif\n",
    "unknown_and_needed": CHAR_GUARD + "\n#error \"needs -funsigned-char\"\n#endif\n",
    "unknown_with_optimize": "#ifndef __OPTIMIZE__\n#error \"needs -O2\"\n#endif\n",
    "confusing": "#ifdef __FAST_MATH__\n#error \"parse-only\"\n#endif\n",
    "confusing_and_needed_worse": "#ifdef __FAST_MATH__\n#error \"parse-only\"\n#endif\n" +
                                  CHAR_GUARD + "\n#error \"needs -funsigned-char\"\n#error \"still needs it\"\n#endif\n",
    "confusing_and_needed_equal": "#ifdef __FAST_MATH__\n#error \"parse-only\"\n#endif\n" +
                                  CHAR_GUARD + "\n#error \"needs -funsigned-char\"\n#endif\n",
    "many_unknown_with_optimize": "#ifndef __OPTIMIZE__\n#error \"needs -O2\"\n#endif\n",
    "unknown_as_value": "#ifndef __OPTIMIZE__\n#error \"needs -O2\"\n#endif\n",
    "error_text_in_source": "#if defined(__FAST_MATH__) && defined(KEEP)\n#error unknown argument: '-DKEEP'\n#endif\n",
    "xarch_macro": "#if !defined(TMT_VAL) || TMT_VAL != 3\n#error \"needs -D TMT_VAL=3\"\n#endif\n",
}
# The full scan is kept, so libclang's one complaint is the one -ffast-math causes
KEEPS_FULL_ERROR = {"confusing_and_needed_worse", "confusing_and_needed_equal"}
FLAGS = {
    "unsigned_char": [CHAR_FLAG],
    "unknown_to_libclang": [UNKNOWN],
    "unknown_and_needed": [UNKNOWN, CHAR_FLAG],
    "unknown_with_optimize": [UNKNOWN, "-O2"],
    "confusing": [CONFUSING],
    "confusing_and_needed_worse": [CONFUSING, CHAR_FLAG],
    "confusing_and_needed_equal": [CONFUSING, CHAR_FLAG],
    "xarch_macro": ["-arch", ARCH, f"-Xarch_{ARCH}", "-DTMT_VAL=3"],
    "resource_dir": ["-resource-dir", RESOURCE_DIR],
    "many_unknown_with_optimize": [f"{UNKNOWN}{i}" for i in range(1, 6)] + ["-O2"],
    "unknown_as_value": ["-I", UNKNOWN, UNKNOWN, "-O2"],
    "error_text_in_source": [CONFUSING, "-DKEEP"],
    "warning_and_linker": ["-Werror", "-Wall", "-lm"],
    "macro_value": ["-D", "TMT_VAL=3"],
    "dependency": ["-MD", "-MF", "prog.d", "-MQ", "fake.o"],
    "compile_only": ["-g", "-fdiagnostics-color=never"],
}
EXPECT_PARSER = {
    "unsigned_char": [CHAR_FLAG],
    "unknown_and_needed": [CHAR_FLAG],
    "unknown_with_optimize": ["-O2"],
    "confusing_and_needed_worse": [CONFUSING, CHAR_FLAG],
    "confusing_and_needed_equal": [CONFUSING, CHAR_FLAG],
    "xarch_macro": [f"-arch {ARCH} -Xarch_{ARCH} -DTMT_VAL=3"],
    "many_unknown_with_optimize": ["-O2"],
    "unknown_as_value": [f"-I {UNKNOWN} -O2"],
    "error_text_in_source": ["-DKEEP"],
    "resource_dir": [f"-resource-dir {RESOURCE_DIR}"],
    "macro_value": ["-D TMT_VAL=3"],
}
NEVER_PARSER = {
    "unknown_to_libclang": [UNKNOWN],
    "unknown_and_needed": [UNKNOWN],
    "unknown_with_optimize": [UNKNOWN],
    "confusing": [CONFUSING],
    "many_unknown_with_optimize": [UNKNOWN],
    "error_text_in_source": [CONFUSING],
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

skipped = []
for idx, row in enumerate(rows):
    flag, build, pos, parse_arg = row["Flag"], row["Build"], row["Position"], row["ParseArg"]
    if UNSUPPORTED.get(flag):
        skipped.append(f"row {idx} {flag}: {UNSUPPORTED[flag]}")
        continue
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
            "--format", "json", "--quiet", "--exclude-rule", "logical-op", "--exclude-rule", "logical-operand", "prog.c"]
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
    if flag in KEEPS_FULL_ERROR:
        assert scan["parse_error_files"] == 1 and scan["parse_errors"] == 1, ctx
        assert len(scan["diagnostics"]) == 1 and "parse-only" in scan["diagnostics"][0], ctx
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
for note in skipped:
    print(f"[cli] S20 skipped {note}")
print(f"[cli] S20 compiler flags handed to libclang PICT matrix: {len(rows) - len(skipped)}/{len(rows)} rows verified.")
