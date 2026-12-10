#!/usr/bin/env python3
"""PICT matrix for the --full rules judged by rebuilding the source (verification/pict/full_rules.tsv).

Each row writes a function holding one construct of a rule (an arithmetic or bitwise operator, a
unary operator, an if condition, a return value, a call statement, a compound assignment, an
increment) over a type, placed plainly, in a nested block, in a macro, in a constant context or
outside --lines, and lists its mutants with a profile and a tmt:ignore. Where the rule applies, the
mutants are the expected replacements, and each one, written into the source, compiles. In a
macro, a constant context, outside the range or under the narrow profile there are none.

Usage: cli_full_rules.py <tmtc> <scratch dir> <pict tsv>
"""
import csv
import json
import os
import subprocess
import sys

tmtc, scratch, pict_tsv = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]
cc = "/usr/bin/clang" if sys.platform == "darwin" else os.environ.get("TMT_REAL_CC", "cc")

RULE_NAME = {"arith": "arithmetic-op", "bitwise": "bitwise-op", "unary": "unary-op", "cond_const": "condition-const",
             "cond_negate": "condition-negate", "return_value": "return-value", "stmt_remove": "statement-remove",
             "compound_assign": "compound-assign", "inc_dec": "inc-dec"}
CTYPE = {"int": "int", "unsigned": "unsigned", "pointer": "char *", "float": "double"}


def construct(rule, ty):
    """(declarations, statement(s) of the body, the written construct, expected replacements)"""
    t = CTYPE[ty]
    if rule == "arith":
        if ty == "pointer":
            return "", "return p + n;", "p + n", {"((p) - (n))", "(p)"}
        return "", "return a + b;", "a + b", {"((a) - (b))", "(a)"}
    if rule == "bitwise":
        return "", "return a & b;", "a & b", {"((a) | (b))"}
    if rule == "unary":
        if ty == "unsigned":
            return "", "return ~a;", "~a", {"(a)"}
        return "", "return -a;", "-a", {"(a)"}
    if rule in ("cond_const", "cond_negate"):
        exp = {"1", "0"} if rule == "cond_const" else {"!(a)"}
        return "", "if (a) return a;", "a", exp
    if rule == "return_value":
        return "", "return a;", "a", {"0"}
    if rule == "stmt_remove":
        return f"void sink({t});\n", "sink(a);", "sink(a)", {"(void)0"}
    if rule == "compound_assign":
        if ty == "pointer":
            return "", "p += n;", "p += n", {"p -= n"}
        return "", "a += b;", "a += b", {"a -= b"}
    if rule == "inc_dec":
        if ty == "pointer":
            return "", "p++;", "p++", {"p--"}
        return "", "a++;", "a++", {"a--"}
    raise ValueError(rule)


def source(rule, ty, place):
    t = CTYPE[ty]
    decl, body, written, expected = construct(rule, ty)
    params = "char *p, int n" if ty == "pointer" and rule in ("arith", "compound_assign", "inc_dec") else f"{t} a, {t} b"
    ret = t if rule not in ("stmt_remove",) else "void"
    tail = "" if ret == "void" else ("\n  return 0;" if ty != "pointer" else "\n  return p;" if "p" in params else "\n  return b;")
    if place == "macro":
        body = f"DO({body.rstrip(';')});"
        decl = "#define DO(x) x\n" + decl
    elif place == "nested":
        body = "{ for (int k = 0; k < 1; k++) { " + body + " } }"
    elif place == "const_ctx":
        # the construct in an enum value and an array size: no mutant there
        const = {"arith": "3 + 4", "bitwise": "3 & 6", "unary": "-3"}.get(rule, "3 + 4")
        decl += f"enum {{ K = {const} }};\nstatic int table[{const.replace('-', '')} + 1];\n"
        body = f"return ({t})table[0];" if ty != "pointer" else "return p;"
        written = const
    src = f"/* line 1 */\n{decl}{ret} f({params}) {{\n  {body}{tail}\n}}\n"
    return src, written, expected


with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert rows, "empty PICT table"

for idx, row in enumerate(rows):
    rule, ty, place, profile, ignore = row["Rule"], row["Type"], row["Place"], row["Profile"], row["Ignore"]
    ctx = f"row {idx}: {row}"
    proj = os.path.join(scratch, f"row{idx}")
    os.makedirs(proj)
    src, written, expected = source(rule, ty, place)
    if ignore != "none":
        # the directive on the construct's line (the body is on line 3 or later)
        name = RULE_NAME[rule] if ignore == "rule" else ("bitwise-op" if rule != "bitwise" else "arithmetic-op")
        lines = src.split("\n")
        for k, line in enumerate(lines):
            if written in line and (line.startswith("  ") or place == "const_ctx") and k > 0:
                lines[k] = line + f" /* tmt:ignore[{name}] reason */"
                break
        src = "\n".join(lines)
    with open(os.path.join(proj, "f.c"), "w") as f:
        f.write(src)
    args = [tmtc, "list", "--dir", proj, "--no-config", "--format", "json"]
    if profile == "full":
        args.append("--full")
    elif profile == "conventional":
        args.append("--conventional")
    elif profile == "source_only":
        args.append("--source-only")
    if place == "out_of_range":
        args += ["--lines", "f.c:1-1"]
    res = subprocess.run(args + ["f.c"], capture_output=True, text=True, timeout=120)
    assert res.stdout.strip(), (ctx, res.returncode, res.stderr[-400:])
    rp = json.loads(res.stdout)
    mine = [m for m in rp["findings"] if m["rule"] == RULE_NAME[rule]]
    applies = profile != "targeted" and place in ("plain", "nested")
    if place == "const_ctx":
        mine = [m for m in mine if m["line"] <= 3]  # the enum and the array size
    else:
        mine = [m for m in mine if m["original"] == written]
    if not applies:
        assert not mine, (ctx, [(m["original"], m["replacement"]) for m in mine], src)
        continue
    # the construct under test (a nested block's own loop has a condition and an increment too)
    mine = [m for m in mine if m["original"] == written]
    got = {m["replacement"] for m in mine}
    assert expected <= got, (ctx, sorted(got), sorted(expected), src)
    for m in mine:
        assert m["original"] == written, (ctx, m["original"], written)
        verdict_ignored = m.get("verdict") == "ignored"
        assert verdict_ignored == (ignore == "rule"), (ctx, m.get("verdict"), ignore)
        # the mutant written into the source compiles (warnings are not errors: a mutant may leave
        # a value unused)
        lines = src.split("\n")
        at = sum(len(x) + 1 for x in lines[:m["line"] - 1]) + m["col"] - 1
        assert src[at:at + len(written)] == written, (ctx, m["line"], m["col"], src)
        mutated = src[:at] + m["replacement"] + src[at + len(written):]
        with open(os.path.join(proj, "m.c"), "w") as f:
            f.write(mutated)
        comp = subprocess.run([cc, "-std=c11", "-c", "m.c", "-o", "m.o"], cwd=proj, capture_output=True, text=True)
        assert comp.returncode == 0, (ctx, m["replacement"], comp.stderr[-600:], mutated)

print(f"[cli] S28 full rules: {len(rows)} PICT rows, each construct mutated as specified where it applies.")
