#!/usr/bin/env python3
"""PICT matrix for the --full rules judged by rebuilding the source (verification/pict/full_rules.tsv).

Each row writes a function holding one construct of a rule (an arithmetic or bitwise operator, a
unary operator, an if condition, a return value, a call statement, a compound assignment, an
increment) over a type, placed plainly, in a nested block, in a macro, in a constant context or
outside --lines, and lists its mutants with a profile and a tmt:ignore. Where the rule applies, the
mutants are the expected replacements, and each one, written into the source, compiles. In a
macro, a constant context or outside the range there are none; the default profile takes the exchange of
an arithmetic operator without a pointer and a plain condition negated, and nothing else of these.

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
            return "", "return p + n;", "p + n", {"p - n", "(p)"}
        return "", "return a + b;", "a + b", {"a - b", "(a)"}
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
    if profile == "targeted":  # no operand dropped, no pointer moved
        expected = {r for r in expected if rule == "cond_negate" or (rule == "arith" and ty != "pointer" and r != "(a)")}
    applies = bool(expected) and place in ("plain", "nested")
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
    assert expected == got, (ctx, sorted(got), sorted(expected), src)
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

# --- The constructs a review found, through the real rebuild: each mutant's f.c, as the rebuild
#     wrote it, is saved by the test command; none fails to compile, and each says what it should
EDGE = r"""int g(int);
int h(int);
#define STEP(x) g(x); h(x)
int nested(int *a, int i) { return a[i++]++; }
int nested_ca(int *a, int i, int v) { a[i += 1] += v; return i; }
int neg_pre(int i) { return -++i; }
int macro_stmt(int x) { STEP(x); return x; }
int counter(int x) { if (x + __COUNTER__) return 3; return __COUNTER__; }
int multiline(int n) { return n +
  __builtin_LINE(); }
int digraph(int x) {
  if (x
%:define FLAG 3
  + 1) return FLAG;
  return 0;
}
int consts(int x) {
  int a[2 + 3];
  int b[10] = {[1 + 2] = 3};
  static int c = 4 + 5;
  struct { unsigned w : 1 + 2; } s = {0};
  a[0] = x;
  return a[0] + b[3] + c + (int)s.w;
}
int stmtexpr(int x) { return ({ x++; }); }
int stmtexpr2(int x) { return ({ x++; x; }); }
void nine(void) { g(1); g(2); g(3); g(4); g(5); g(6); g(7); g(8); g(9); (void)g(10); }
int sw(int x) {
  switch (x) {
    case 1: if (x) return 1; break;
    case 2 ... 4: if (x > 2) return 2; break;
    case 5: return g(x == 5) + g(x - 5);
  }
  return 0;
}
int elvis(int x) { return (x++) ?: 7; }
int loop(int x) { while (1) { if (x) break; } return 0U; }
double zero_d(void) { return 0.0; }
int paren0(void) { return (0); }
void *np(void) { return (void *)0; }
int init_cmp(int x) { int y = g(x < 3) + g(x * 2); return y; }
int mbreak(int n) {
  while (n) {
#define STOP break
    STOP;
#undef STOP
    g(n);
    n--;
  }
  return n;
}
#ifndef __clang__
static int __builtin_COLUMN(void) { return 1; } /* GCC has it in C++ only */
#endif
int col(int n) { return n + __builtin_COLUMN(); }
int cm(int a, int b) { return a /* units */ + b; }
int matches(const char *, const char *);
int bidi(const char *s) { if (matches(s, "\u2067tag")) return 1; return 0; }
int sec(void) { return (/* value */ { g(1); }); }
int fp(int mode) { int (*fn)(int) = mode ? g : h; return fn(1); }
int pa(int n, int a[n + 1]) { return a[0] + n; }
void ps(int x) { (g(x)); }
int fe(int x) { if ((g(x), 1)) return 1; return 0; }
int wide(void) { if ((unsigned __int128)1 << 64) return 1; return 0; }
int swid(int x) { switch (x) { case 1: break; } return x < 3; }
"""
EDGE = EDGE.replace("\\u2067", "\u2067")
EDGE_T = r"""int g(int x) { return x; }
int h(int x) { return x; }
int nested(int *, int); int nested_ca(int *, int, int); int neg_pre(int); int macro_stmt(int); int counter(int);
int multiline(int); int digraph(int); int consts(int); int stmtexpr(int); int stmtexpr2(int); void nine(void);
int sw(int); int elvis(int); int loop(int); double zero_d(void); int paren0(void); void *np(void); int init_cmp(int);
int mbreak(int); int col(int); int cm(int, int); int bidi(const char *); int sec(void); int fp(int); int pa(int, int *);
void ps(int); int fe(int); int wide(void); int swid(int);
int matches(const char *a, const char *b) { return a == b; }
int main(void) {
  int a[4] = {0};
  return nested(a, 0) + nested_ca(a, 0, 1) + neg_pre(1) + macro_stmt(1) + counter(1) + multiline(1) + digraph(1) +
         consts(1) + stmtexpr(1) + stmtexpr2(1) + sw(1) + elvis(1) + loop(1) + (int)zero_d() + paren0() + (np() != 0) + init_cmp(1) +
         mbreak(2) + col(1) + cm(1, 2) + bidi("") + sec() + fp(1) + pa(1, a) + fe(1) + wide() + swid(1) < 0;
}
"""
proj = os.path.join(scratch, "edge")
dump = os.path.join(scratch, "edge-dump")
os.makedirs(proj)
os.makedirs(dump)
with open(os.path.join(proj, "f.c"), "w") as f:
    f.write(EDGE)
with open(os.path.join(proj, "t.c"), "w") as f:
    f.write(EDGE_T)
res = subprocess.run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "--full", "f.c"],
                     capture_output=True, text=True, timeout=300)
rp = json.loads(res.stdout)
fs = rp["findings"]


def of(fn, rule=None):
    return [(m["original"], m["replacement"]) for m in fs if m["fn"] == fn and (rule is None or m["rule"] == rule)]


# the outer operator, not the one inside the subscript
assert ("a[i++]++", "a[i++]--") in of("nested", "inc-dec") and ("i++", "i--") in of("nested", "inc-dec"), of("nested")
assert len(of("nested", "inc-dec")) == 2, of("nested")
assert ("a[i += 1] += v", "a[i += 1] -= v") in of("nested_ca", "compound-assign"), of("nested_ca")
assert len(of("nested_ca", "compound-assign")) == 2, of("nested_ca")
# macros (one expanding to two statements, __COUNTER__, __builtin_LINE() over two lines, a digraph directive)
assert not of("macro_stmt", "statement-remove"), of("macro_stmt")
assert not [f for f in fs if f["fn"] == "counter" and "__COUNTER__" in f["original"] and f["rule"] != "guard-outcome"], \
    of("counter")
# a guard's mutant writes the condition once, as it is, so __COUNTER__ keeps its value
assert of("counter", "guard-outcome") == [("x + __COUNTER__", "((x + __COUNTER__) && 0)")], of("counter")
assert not [o for o, _ in of("multiline") if "__builtin_LINE" in o], of("multiline")
assert not [o for o, _ in of("digraph") if "FLAG" in o or "%:" in o], of("digraph")
# constant contexts in a block: array sizes, designators, static initializers, bit-field widths
assert not [o for o, _ in of("consts") if o in ("2 + 3", "1 + 2", "4 + 5")], of("consts")
# a statement expression's value stays; earlier statements may go
assert not of("stmtexpr", "statement-remove") and of("stmtexpr2", "statement-remove") == [("x++", "(void)0")], \
    (of("stmtexpr"), of("stmtexpr2"))
# every statement of a long block, a call cast to void
assert len(of("nine", "statement-remove")) == 10, of("nine")
# below a declaration's initializer and in a case: comparisons as under the default profile, the
# new rules as well
dflt = json.loads(subprocess.run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "f.c"],
                                 capture_output=True, text=True, timeout=300).stdout)["findings"]
for fn, cmp_text, arith in (("init_cmp", "x < 3", "x * 2"), ("sw", "x == 5", "x - 5")):
    assert [m for m in dflt if m["fn"] == fn and m["original"] == cmp_text], (fn, [(m["fn"], m["original"]) for m in dflt])
    assert [o for o, _ in of(fn, "arithmetic-op") if o == arith], (fn, of(fn))
# the ids of the comparison, logical and loop-control mutants are those 0.4.0 gave (0e70192), under
# either profile (sw aside: its case range's statement was not visited then, and its break of a
# switch in no loop is gone)
OLD_IDS = {("init_cmp", "x <= 3"): "d8168c3b0e59e86a", ("init_cmp", "x >= 3"): "b00c9b6c78d49c63",
           ("init_cmp", "x < 2"): "fbcba23bac1caa63", ("init_cmp", "x < 4"): "b7a41150593d4646",
           # after a case whose statement is a break (counted as 0.4.0 did not)
           ("swid", "x <= 3"): "47e88d560fac7459", ("swid", "x >= 3"): "7a8f8650244bf2a3",
           ("swid", "x < 2"): "3fd881de3afc8f74", ("swid", "x < 4"): "76f8798ed4fc004f"}
for prof_fs, extra in ((dflt, {}), (fs, {("loop", "continue"): "cfdfc851fdffb86c"})):
    got = {(m["fn"], m["replacement"]): m["id"] for m in prof_fs
           if m["fn"] != "sw" and (m["rule"].startswith("comparison") or m["rule"] in ("integer-threshold", "logical-op",
                                                                                      "logical-operand", "loop-control"))}
    assert got == {**OLD_IDS, **extra}, got
# a rule the default profile takes a part of gives the ids of --full: numbering does not depend on the profile
full_ids = {(m["rule"], m["line"], m["col"], m["replacement"]): m["id"] for m in fs}
assert len(dflt) > 30 and all(full_ids.get((m["rule"], m["line"], m["col"], m["replacement"])) == m["id"] for m in dflt), \
    [(m["rule"], m["original"], m["id"]) for m in dflt if full_ids.get((m["rule"], m["line"], m["col"], m["replacement"])) != m["id"]]
# a break from a macro is not rewritten (the text there is the invocation)
assert not of("mbreak", "loop-control"), of("mbreak")
# what reads its own column, a string the record would not keep as it is: no site there
assert not [o for o, _ in of("col") if "__builtin_COLUMN" in o], of("col")
assert not of("bidi", "condition-const") and not of("bidi", "condition-negate"), of("bidi")
# swapped in place: the comment between operand and operator stays
assert ("a /* units */ + b", "a /* units */ - b") in of("cm", "arithmetic-op"), of("cm")
# a statement expression after a comment still gives its value; a statement in parentheses goes
assert not of("sec", "statement-remove"), of("sec")
assert of("ps", "statement-remove") == [("(g(x))", "(void)0")], of("ps")
# the initializer of a function pointer is found; a parameter's array size is no site
assert [r for o, r in of("fp", "condition-const") if o == "mode"], of("fp")
assert not [o for o, _ in of("pa") if o == "n + 1"], of("pa")
# a constant condition with an effect, or wider than 64 bits, gets both constants
assert {r for o, r in of("fe", "condition-const")} == {"0", "1"}, of("fe")
assert {r for o, r in of("wide", "condition-const")} == {"0", "1"}, of("wide")
# the break of a switch in no loop stays a break (continue would not compile)
assert not of("sw", "loop-control"), of("sw")
# the conditions in a switch's cases, a GNU case range too
assert ("x", "0") in of("sw", "condition-const") and ("x > 2", "0") in of("sw", "condition-const"), of("sw")
# GNU ?: holds its condition twice: one site
assert of("elvis", "inc-dec") == [("x++", "x--")], of("elvis")
# no mutant writes the value there already
assert ("1", "1") not in of("loop", "condition-const") and ("1", "0") in of("loop", "condition-const"), of("loop")
assert of("loop", "return-value") == [("0U", "1")], of("loop")
assert of("zero_d", "return-value") == [("0.0", "1")] and of("paren0", "return-value") == [("(0)", "1")], \
    (of("zero_d"), of("paren0"))
assert not of("np", "return-value"), of("np")

# through the rebuild: none fails to compile, each written as listed
# (--timeout-as-killed: a condition of while (1) made 0 never ends)
# (--source-only: every one through the rebuild, those with a probe too)
res = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--source-only", "-j", "4",
                      "--timeout-as-killed",
                      "--build-cmd", "$CC -std=gnu11 -w f.c t.c -o app",
                      "--test-cmd", f'cp f.c "{dump}/$(mktemp -u XXXXXXXX).c"; ./app', "f.c"],
                     capture_output=True, text=True, timeout=1800)
rp = json.loads(res.stdout)
assert rp["evaluation"] == "complete" and rp["summary"]["non_viable"] == 0 and rp["summary"]["incomplete"] == 0, \
    (rp["summary"], [(m["original"], m["replacement"], m.get("detail")) for m in rp["findings"]
                     if m["verdict"] in ("non-viable", "incomplete", "error")][:8])
written = []
for name in os.listdir(dump):
    with open(os.path.join(dump, name)) as f:
        written.append(f.read())


def lines_of(prefix):
    return {ln for text in written for ln in text.split("\n") if ln.startswith(prefix)}


# each mutant of the line writes its own change (the outer ++ at the end, the inner one in the
# subscript), and -- after a - is written apart from it
assert lines_of("int nested(") == {"int nested(int *a, int i) { return a[i++]++; }",
                                   "int nested(int *a, int i) { return a[i++]--; }",
                                   "int nested(int *a, int i) { return a[i--]++; }",
                                   "int nested(int *a, int i) { return 0; }"}, lines_of("int nested(")
assert lines_of("int nested_ca(") == {"int nested_ca(int *a, int i, int v) { a[i += 1] += v; return i; }",
                                      "int nested_ca(int *a, int i, int v) { a[i += 1] -= v; return i; }",
                                      "int nested_ca(int *a, int i, int v) { a[i -= 1] += v; return i; }",
                                      "int nested_ca(int *a, int i, int v) { (void)0; return i; }",
                                      "int nested_ca(int *a, int i, int v) { a[i += 1] += v; return 0; }"}, \
    lines_of("int nested_ca(")
assert "int cm(int a, int b) { return a /* units */ - b; }" in lines_of("int cm("), lines_of("int cm(")
assert lines_of("int neg_pre(") == {"int neg_pre(int i) { return -++i; }", "int neg_pre(int i) { return - --i; }",
                                    "int neg_pre(int i) { return (++i); }", "int neg_pre(int i) { return 0; }"}, \
    lines_of("int neg_pre(")
print("[cli] S28 full rules: nested operators, macros, constant contexts, statement expressions, cases and constants.")

# --- A trigraph and a digraph split by a line splice are directives too (C11: trigraphs on)
tri = os.path.join(scratch, "tri")
os.makedirs(tri)
with open(os.path.join(tri, "f.c"), "w") as f:
    f.write("int tri(int x) {\n  return x +\n??=define FEATURE 1\n  1;\n}\n"
            "int dig(int x) {\n  return x +\n%\\\n:define FEATURE2 1\n  1;\n}\n"
            "int plain(int x) {\n  return x +\n  1;\n}\n")
res = subprocess.run([tmtc, "list", "--dir", tri, "--no-config", "--format", "json", "--full", "--parse-arg", "-std=c11",
                      "f.c"], capture_output=True, text=True, timeout=120)
tf = json.loads(res.stdout)["findings"]
assert not [m for m in tf if m["fn"] in ("tri", "dig") and m["rule"] in ("arithmetic-op", "return-value")], \
    [(m["fn"], m["original"]) for m in tf]
assert [m for m in tf if m["fn"] == "plain" and m["rule"] == "arithmetic-op"], tf
print("[cli] S28 full rules: trigraph and spliced digraph directives.")

# --- Switched operators take slots of a part of the table only: 32768 helpers with arithmetic before a comparison
big = os.path.join(scratch, "slots")
os.makedirs(big)
with open(os.path.join(big, "f.c"), "w") as f:
    for k in range(32768):
        f.write(f"int f_{k}(int x) {{ return x + 1; }}\n")
    f.write("int lt(int a, int b) { return a < b; }\n")
with open(os.path.join(big, "t.c"), "w") as f:
    f.write("int lt(int, int);\nint main(void) { return lt(1, 2) && !lt(2, 2) ? 0 : 1; }\n")
res = subprocess.run([tmtc, "analyze", "--dir", big, "--no-config", "--format", "json", "--full", "--rule",
                      "comparison-boundary", "--build-cmd", "$CC -w f.c t.c -o app", "--test-cmd", "./app", "f.c"],
                     capture_output=True, text=True, timeout=1800)
rp = json.loads(res.stdout) if res.stdout.strip() else None
assert rp and rp["evaluation"] == "complete" and rp["summary"]["killed"] >= 1, \
    (res.returncode, rp and rp["summary"], res.stderr[-600:])
print("[cli] S28 full rules: thousands of arithmetic sites leave the comparisons their runtime slots.")
