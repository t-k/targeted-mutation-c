#!/usr/bin/env python3
"""PICT matrix for zero-site / libclang-diagnostic reporting (verification/pict/zero_site_diagnostics.tsv).

Usage: cli_zero_site_diagnostics.py <tmtc> <scratch dir> <pict tsv>
"""
import csv
import json
import os
import re
import subprocess
import sys

tmtc, scratch, pict_tsv = sys.argv[1], sys.argv[2], sys.argv[3]
# Of its own: stderr names what other programs leave in a shared one during a run (parser-1a2b.o)
os.environ["TMPDIR"] = os.path.join(os.path.abspath(scratch), "tmp")
os.makedirs(os.environ["TMPDIR"], exist_ok=True)

DIAG_TEXT = "fixture parser-only failure"
BUILD_CMD = "$CC -std=c11 a.c -o a_bin"
# Seen by libclang only (--parse-arg never reaches the real compiler), so the build still succeeds
PARSER_ONLY_DEFINE = "-DTMT_FIXTURE_PARSE_ERROR"


def write_fixture(proj, parse, decl_start):
    """a.c that fails to parse only when libclang is handed PARSER_ONLY_DEFINE."""
    ret = "bool" if decl_start == "header_macro" else "int"
    body = [
        f"{ret} in_range(int v) {{",
        "  return v >= 10;",
        "}",
        "int main(void) { return (in_range(10) && !in_range(9)) ? 0 : 1; }",
    ]
    lines = ["/* fixture */", "/* no candidates on the first two lines */", "#include <stdbool.h>"]
    if parse == "error_with_sites":
        lines += ["#ifdef TMT_FIXTURE_PARSE_ERROR", f"#error {DIAG_TEXT}", "#endif"] + body
    elif parse == "error_no_sites":
        lines += ["#ifndef TMT_FIXTURE_PARSE_ERROR"] + body + ["#else", f"#error {DIAG_TEXT}", "#endif"]
    else:
        lines += body
    os.makedirs(proj, exist_ok=True)
    with open(os.path.join(proj, "a.c"), "w") as f:
        f.write("\n".join(lines) + "\n")
    return lines.index("  return v >= 10;") + 1


def run_case(proj, row, target_line):
    cmd = [tmtc]
    if row["Mode"] == "list":
        cmd += ["list", "--dir", proj]
    else:
        cmd += ["analyze", "--dir", proj, "--no-config", "--build-cmd", BUILD_CMD, "--test-cmd", "./a_bin"]
        if row["Mode"] == "analyze_source_only":
            cmd += ["--source-only"]
    if row["Scope"] == "lines_hit":
        cmd += ["--lines", f"a.c:{target_line}-{target_line}"]
    elif row["Scope"] == "lines_miss":
        cmd += ["--lines", "a.c:1-2"]
    if row["Quiet"] == "yes":
        cmd += ["--quiet"]
    if row["Parse"] != "clean":
        cmd += ["--parse-arg", PARSER_ONLY_DEFINE]
    # the && of the fixture's own test is not under test
    cmd += ["--exclude-rule", "logical-op", "--exclude-rule", "logical-operand", "--exclude-rule", "unary-op"]
    cmd += ["--format", row["Format"], "a.c"]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=120)


def mutant_count(fmt, out):
    if fmt == "json":
        return json.loads(out)["summary"]["mutants_total"]
    if fmt == "markdown":
        m = re.search(r"\| Sites \| (\d+) \|", out)
        assert m, out
        return int(m.group(1))
    m = re.search(r"(\d+) sites, (\d+) mutants", out)
    assert m, out
    return int(m.group(2))


def check_case(row, res):
    ctx = f"{row}\nrc={res.returncode}\nstdout={res.stdout}\nstderr={res.stderr}"
    fmt, parse, quiet = row["Format"], row["Parse"], row["Quiet"] == "yes"
    zero = parse == "error_no_sites" or row["Scope"] == "lines_miss"
    unparsed = parse != "clean"

    if quiet:
        assert "[tmtc] warning" not in res.stderr, ctx

    if zero and unparsed:
        # Could not parse: must fail loudly and carry the diagnostic text and parser arguments
        assert res.returncode == 1, ctx
        assert DIAG_TEXT in res.stdout, ctx
        assert "-iquote" in res.stdout, ctx
        if fmt == "json":
            rep = json.loads(res.stdout)
            assert rep["evaluation"] == "baseline-failed", ctx
            assert rep["scan"]["parse_error_files"] == 1, ctx
            assert rep["scan"]["parse_errors"] >= 1, ctx
            assert any(DIAG_TEXT in d for d in rep["scan"]["diagnostics"]), ctx
            assert rep["scan"]["parser_args_file"] == "a.c", ctx
            assert PARSER_ONLY_DEFINE in rep["scan"]["parser_args"], ctx
            if row["Mode"] == "analyze_probe":
                assert "-std=c11" in rep["scan"]["parser_args"], ctx
        else:
            assert "could not be fully parsed" in res.stdout, ctx
        return

    if zero:
        # Parsed cleanly but nothing in scope: exit 0 and say why
        assert res.returncode == 0, ctx
        assert DIAG_TEXT not in res.stdout + res.stderr, ctx
        if fmt == "json":
            rep = json.loads(res.stdout)
            assert rep["evaluation"] == "complete", ctx
            assert rep["summary"]["mutants_total"] == 0, ctx
            assert rep["scan"]["files_scanned"] == 1, ctx
            assert rep["scan"]["parse_errors"] == 0, ctx
            assert rep["scan"]["out_of_range"] >= 1, ctx
            assert rep["scan"]["parser_args_file"] == "a.c", ctx
        else:
            assert "source parsed cleanly" in res.stdout, ctx
            assert re.search(r"[1-9]\d* outside --lines", res.stdout), ctx
            assert "parser arguments for 'a.c'" in res.stdout, ctx
            if fmt == "markdown":
                assert "### Scan diagnostics" in res.stdout, ctx
        return

    # Mutants exist (a header-macro return type such as C11 `bool` must not hide the function)
    assert res.returncode == 0, ctx
    assert mutant_count(fmt, res.stdout) >= 1, ctx
    if unparsed:
        if not quiet:
            assert DIAG_TEXT in res.stderr, ctx
        if fmt == "json":
            assert json.loads(res.stdout)["scan"]["parse_errors"] >= 1, ctx
        else:
            assert "parse error:" in res.stdout and DIAG_TEXT in res.stdout, ctx
    else:
        assert "parse" not in res.stderr, ctx
        if fmt == "json":
            assert json.loads(res.stdout)["scan"]["parse_errors"] == 0, ctx
        else:
            assert "scan:" not in res.stdout and "Scan diagnostics" not in res.stdout, ctx


def run(args, cwd=None, env=None):
    return subprocess.run([tmtc] + args, capture_output=True, text=True, timeout=120, cwd=cwd, env=env)


def test_parse_arg_supplies_include_path():
    """The reported case: `list` cannot find a header outside the file's directory and the project root."""
    proj = os.path.join(scratch, "parse_arg_include")
    os.makedirs(os.path.join(proj, "runtime"), exist_ok=True)
    os.makedirs(os.path.join(proj, "src"), exist_ok=True)
    with open(os.path.join(proj, "runtime", "plat.h"), "w") as f:
        f.write("#include <stdbool.h>\n#define LIMIT 10\n")
    with open(os.path.join(proj, "src", "a.c"), "w") as f:
        f.write('#include "plat.h"\nbool in_range(int v) {\n  return v >= LIMIT;\n}\n')

    res = run(["list", "--dir", proj, "--no-config", "--format", "json", "src/a.c"])
    rep = json.loads(res.stdout)
    assert res.returncode == 1 and rep["evaluation"] == "baseline-failed", res
    assert "'plat.h' file not found" in rep["error"], rep
    assert "--parse-arg" in rep["error"], rep
    assert "plat.h" in res.stderr, res

    res = run(["list", "--dir", proj, "--no-config", "--format", "json", "--parse-arg", "-Iruntime", "src/a.c"], cwd=proj)
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["summary"]["mutants_total"] >= 2, res
    assert rep["scan"]["parse_errors"] == 0, rep

    # A relative path means "relative to the project", wherever tmtc is started from
    res = run(["list", "--dir", proj, "--no-config", "--format", "json", "--parse-arg", "-Iruntime", "src/a.c"],
              cwd=scratch)
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["summary"]["mutants_total"] >= 2, res
    assert rep["scan"]["parse_errors"] == 0, rep

    # tmt.toml parse_arg is the default; analyze needs it for the direct header scan too
    with open(os.path.join(proj, "tmt.toml"), "w") as f:
        f.write(f'parse_arg = "-I{proj}/runtime"\n')
    res = run(["list", "--dir", proj, "--format", "json", "src/a.c"])
    assert res.returncode == 0 and json.loads(res.stdout)["summary"]["mutants_total"] >= 2, res


def test_parse_arg_rejects_bad_values():
    proj = os.path.join(scratch, "parse_arg_limits")
    os.makedirs(proj, exist_ok=True)
    with open(os.path.join(proj, "a.c"), "w") as f:
        f.write("int f(int v) { return v > 1; }\n")
    base = ["list", "--dir", proj, "--no-config"]

    ok = base + sum((["--parse-arg", f"-DA{i}"] for i in range(256)), []) + ["a.c"]
    assert run(ok).returncode == 0
    res = run(base + sum((["--parse-arg", f"-DA{i}"] for i in range(257)), []) + ["a.c"])
    assert res.returncode == 1 and "too many parse arguments (maximum 256)" in res.stderr, res

    assert run(base + ["--parse-arg", "-D" + "x" * 253, "a.c"]).returncode == 0  # 255 bytes
    res = run(base + ["--parse-arg", "-D" + "x" * 254, "a.c"])  # 256 bytes
    assert res.returncode == 1 and "exceeds maximum length (255 bytes; got 256)" in res.stderr, res

    res = run(base + ["--parse-arg", "-DA\x1fB", "a.c"])
    assert res.returncode == 1 and "control character" in res.stderr, res
    res = run(base + ["--parse-arg", "", "a.c"])
    assert res.returncode == 1 and "must not be empty" in res.stderr, res
    res = run(base + ["a.c", "--parse-arg"])
    assert res.returncode == 1 and "--parse-arg requires a value" in res.stderr, res

    with open(os.path.join(proj, "tmt.toml"), "w") as f:
        f.write("\n".join(f'parse_arg = "-DT{i}"' for i in range(257)) + "\n")
    res = run(["list", "--dir", proj, "a.c"])
    assert res.returncode == 1 and "tmt.toml:257: too many parse arguments" in res.stderr, res


def test_failed_instrumented_compile_is_not_silent():
    """A link command with direct .c inputs must not fall back to the plain source without saying so."""
    proj = os.path.join(scratch, "inst_compile_fail")
    os.makedirs(proj, exist_ok=True)
    with open(os.path.join(proj, "a.c"), "w") as f:
        f.write("int in_range(int v) {\n  return v >= 10;\n}\n"
                "int main(void) { return (in_range(10) && !in_range(9)) ? 0 : 1; }\n")
    wrapper = os.path.join(proj, "flaky_cc.sh")
    with open(wrapper, "w") as f:
        f.write('#!/bin/sh\ncase "$*" in */inst/tu_*) exit 1 ;; esac\nexec cc "$@"\n')
    os.chmod(wrapper, 0o755)
    env = dict(os.environ, TMT_REAL_CC=wrapper)
    res = run(["analyze", "--dir", proj, "--no-config", "--build-cmd", "$CC -std=c11 a.c -o a_bin",
               "--test-cmd", "./a_bin", "--format", "json", "a.c"], env=env)
    rep = json.loads(res.stdout)
    assert res.returncode == 3, res
    assert rep["evaluation"] == "incomplete", rep
    assert "could not instrument a target source (first: a.c instrumented-compile-failed)" in res.stderr, res

    # A kept --work-dir: the failure is reported again while it lasts, and is gone once the build is fixed
    work = os.path.join(proj, "kept-work")
    # the && in main() has survivors by design; this is about the comparison in in_range()
    args = ["analyze", "--dir", proj, "--no-config", "--exclude-rule", "logical-op", "--exclude-rule",
            "logical-operand", "--work-dir", work, "--build-cmd", "$CC -std=c11 a.c -o a_bin", "--test-cmd", "./a_bin", "--format", "json", "a.c"]
    res = run(args, env=env)
    assert res.returncode == 3, res
    res = run(args)
    rep = json.loads(res.stdout)
    assert res.returncode == 0 and rep["evaluation"] == "complete", res
    assert rep["summary"]["killed"] == rep["summary"]["mutants_total"] >= 2, rep


with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert len(rows) >= 10, f"unexpectedly small PICT table: {len(rows)}"

for idx, row in enumerate(rows, 1):
    proj = os.path.join(scratch, f"case{idx}")
    target_line = write_fixture(proj, row["Parse"], row["DeclStart"])
    check_case(row, run_case(proj, row, target_line))

test_parse_arg_supplies_include_path()
test_parse_arg_rejects_bad_values()
test_failed_instrumented_compile_is_not_silent()
print(f"[cli] S15 zero-site / libclang diagnostics PICT matrix ({len(rows)} cases) + --parse-arg / "
      "instrumented-compile-failure checks verified.")
