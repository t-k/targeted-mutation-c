#!/usr/bin/env python3
"""The rules the default profile takes beside comparisons: &&/||, !, plain conditions, guards, + - * / %.

1. PICT matrix (verification/pict/broad_targeted.tsv): each row is a function with one construct over an
   operand type, in a place, with a test that kills its mutants, only reaches them, or never calls the
   function. The rows of a profile and a compiler share one project and one run. The mutants, whether they
   run in the one instrumented build, and the verdicts have to be the row's.
2. The verdicts of the instrumented build are those of rebuilding the source for each mutant.
3. Single cases: short circuit, operands evaluated once, constants, dead branches, unreached mutants never
   run, reached but unchanged values, a probe the compiler refuses, the rules a run leaves out, runtime slots
   under parallel compiles and used up, floating point, wrapping, lifetimes, the source's own names, conditions of
   if constexpr, C++ operators and overloads.

Usage: cli_broad_targeted.py <tmtc> <scratch dir> <pict tsv> [<case>...] (with cases: those alone, without the matrix)
"""
import concurrent.futures
import csv
import fcntl
import json
import os
import re
import shutil
import subprocess
import sys
import time

tmtc, scratch, pict_tsv = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]
COMPARISONS = ["comparison-boundary", "comparison-negation", "integer-threshold", "comparison-margin"]
SWITCHED = {"arithmetic-op", "unary-op", "condition-negate", "guard-outcome"}


def run_tmtc(proj, args, env=None):
    r = subprocess.run([tmtc, args[0], "--dir", proj, "--no-config", "--format", "json"] + args[1:],
                       capture_output=True, text=True, timeout=900, env=dict(os.environ, **(env or {})))
    assert r.returncode in (0, 2), (proj, args, r.returncode, r.stdout[-1500:], r.stderr[-1500:])
    return json.loads(r.stdout), r.stderr


def project(name, files):
    proj = os.path.join(scratch, name)
    os.makedirs(proj)
    for fn, text in files.items():
        with open(os.path.join(proj, fn), "w") as f:
            f.write(text)
    return proj


def analyze(proj, src="f.c", build="$CC -std=c11 -O1 f.c t.c -o t", args=(), env=None):
    return run_tmtc(proj, ["analyze", "--build-cmd", build, "--test-cmd", "./t", *args, src], env)


def gnu_cxx():
    """A g++ that is GCC's (macOS has a clang of that name first on its path), or None"""
    for folder in os.environ.get("PATH", "").split(os.pathsep):
        for name in ["g++"] + [f"g++-{n}" for n in range(20, 8, -1)]:
            path = shutil.which(name, path=folder)
            if path and "Free Software Foundation" in subprocess.run([path, "--version"], capture_output=True, text=True).stdout:
                return path
    return None


def by_fn(rep, fn):
    return [m for m in rep["findings"] if m["fn"].split("(")[0].split("::")[-1] == fn]


# ---- 1. the matrix ----

CTYPE = {"int": "int", "unsigned": "unsigned", "long": "long", "uchar": "unsigned char", "size": "size_t",
         "double": "double", "float": "float", "fused": "double", "enum": "en", "class": "cl"}
ARITH = {"add": ("+", "-"), "sub": ("-", "+"), "mul": ("*", "/"), "div": ("/", "*"), "rem": ("%", "*")}
RESULT = {"add": 9, "sub": 3, "mul": 18, "div": 2, "rem": 0}
BUILD = {"c11": ("f.c", "t.c", "$CC -std=c11"), "gnu89": ("f.c", "t.c", "$CC -std=gnu89"),
         "cxx": ("f.c", "t.c", "$CXX -x c++ -std=c++17")}


def row_code(i, row):
    """(source, prototype, checks that kill, a call that checks nothing, {(rule, original, replacement)}, probed)"""
    c, ty, place = row["Construct"], row["Operand"], row["Place"]
    # what may call a C++ operator, and floating arithmetic, is judged by rebuilding
    overloads = ty == "class" or (ty == "enum" and row["Compiler"] == "cxx")
    f, probed, pre = f"f{i}", not overloads, ""
    want = set()
    v = "(en)" if ty == "enum" else ""
    if c in ARITH:
        op, other = ARITH[c]
        res = "double" if ty in ("double", "float", "fused") else "long"
        probed = probed and res != "double"
        if ty == "pointer":
            # p - n is what --full makes of it; the default leaves pointers alone
            params, expr, call, good = "char *a, int b", f"a {op} b", f"{f}(buf + 6, 3)", RESULT[c]
            res = "long"
            text = f"(long)(a {op} b - buf)"
        elif ty == "bitfield":
            pre = f"struct s{i} {{ int v : 5; }};\n"
            params, expr, call, good = "int n, int b", f"s.v {op} b", f"{f}(6, 3)", RESULT[c]
            text = expr
            want = {("arithmetic-op", expr, f"s.v {other} b")}
        elif ty == "fused":
            params, call = "double a, double b, double c", f"{f}(6, 3, 2)"
            expr, good = f"a * b {op} c", 18 + (2 if c == "add" else -2)
            text = expr
            want = {("arithmetic-op", expr, f"a * b {other} c"), ("arithmetic-op", "a * b", "a / b")}
        else:
            params, expr, call, good = f"{CTYPE[ty]} a, {CTYPE[ty]} b", f"a {op} b", f"{f}({v}6, {v}3)", RESULT[c]
            text = expr
            want = {("arithmetic-op", expr, f"a {other} b")}
        local = f"struct s{i} s; s.v = n; " if ty == "bitfield" else ""
        if place == "const_ctx":
            pre, want, expr = "", set(), f"3 {op} 4"
            body = (f"static int t[(3 {op} 4) + 9]; enum {{ K = 3 {op} 4 }}; static int s = 3 {op} 4; (void)b; t[0] = 0; "
                    f"switch (a) {{ case 3 {op} 4: (void)s; return K; }} return t[0];")
        elif place == "macro":
            body, want = f"{local}return ({res})KEEP({text});", set()
        elif place == "return_expr":
            body = f"{local}return {text};"
        elif place == "nested":
            body = f"int k; {res} r = 0; {local}{{ for (k = 0; k < 1; k++) {{ r = {text}; }} }} return r;"
            if ty == "bitfield":
                body = f"struct s{i} s; int k; {res} r = 0; s.v = n; {{ for (k = 0; k < 1; k++) {{ r = {text}; }} }} return r;"
        else:
            body = f"{local}{{ {res} r = {text}; return r; }}"
        return f"{pre}{res} {f}({params}) {{ {body} }}\n", f"{res} {f}({params});\n", [f"{call} == {good}"], call, want, probed
    t = "char *" if ty == "pointer" else CTYPE[ty] + " "
    yes, no = "buf" if ty == "pointer" else v + "1", v + "0"
    if c in ("and", "or"):
        op = "&&" if c == "and" else "||"
        params, text = f"{t}a, {t}b", f"a {op} b"
        checks = [f"{f}({x}, {y}) == {int((x != no and y != no) if c == 'and' else (x != no or y != no))}"
                  for x in (yes, no) for y in (yes, no)]
        call = f"{f}({yes}, {yes})"
        swap = "(a || b)" if c == "and" else "((a) && (b))"
        left, right = "(!!(a))", "(!!(b))"
        if overloads:
            left, right = "((a) ? true : false)", "((b) ? true : false)"
            swap = f"({left} {'||' if c == 'and' else '&&'} {right})"
        want = {("logical-op", text, swap), ("logical-operand", text, left), ("logical-operand", text, right)}
    elif c == "not":
        params, text, call = f"{t}a", "!a", f"{f}({yes})"
        checks, want = [f"{call} == 0"], {("unary-op", "!a", "((a) ? true : false)" if overloads else "(!!(a))")}
    elif c == "null_eq":
        params, text, call = "char *a", "a == NULL", f"{f}(buf)"
        checks, want = [f"{call} == 0", f"{f}(0) == 1"], {("comparison-negation", text, "a != NULL")}
    else:
        params, call = f"{t}a", f"{f}({yes})"
        negate, skip = ("condition-negate", "a", "!(a)"), ("guard-outcome", "a", "((a) && 0)")
        if overloads:
            negate, skip = ("condition-negate", "a", "((a) ? false : true)"), ("guard-outcome", "a", "(((a) ? true : false) && false)")
        body, good, want = {
            "plain_if": ("int r = 0; if (a) r = 1; else r = 2; return r;", 1, {negate}),
            "plain_while": ("int r = 0; while (a) { r++; a = " + v + "0; } return r;", 1, {negate}),
            "guard_return": ("if (a) return 7; return 1;", 7, {negate, skip}),
            "guard_continue": ("int r = 0, k; for (k = 0; k < 2; k++) { if (a) continue; r++; } return r;", 0, {negate, skip}),
        }[c]
        if place == "nested":
            body = "{ { " + body + " } }"
        return f"int {f}({params}) {{ {body} }}\n", f"int {f}({params});\n", [f"{call} == {good}"], call, want, probed
    if place == "macro":
        body, want = f"return KEEP({text});", set()
    elif place == "return_expr":
        body = f"return {text};"
    elif place == "nested":
        body = f"int k, r = 0; for (k = 0; k < 1; k++) {{ r = {text}; }} return r;"
    else:
        body = f"int r = {text}; return r;"
    return f"int {f}({params}) {{ {body} }}\n", f"int {f}({params});\n", checks, call, want, probed


HEAD = """#include <stddef.h>
#define KEEP(x) (x)
extern char buf[16];
typedef enum { en0, en1, en3 = 3, en6 = 6 } en;
#ifdef __cplusplus
struct cl { int v; cl(int x) : v(x) {} operator int() const { return v; } };
#endif
"""


def group_project(key, members):
    profile, compiler = key
    src_name, test_name, cc = BUILD[compiler]
    src, protos, calls = HEAD, HEAD + "char buf[16];\n", ""
    expect = []
    for i, row in members:
        text, proto, checks, call, want, probed = row_code(i, row)
        src, protos = src + text, protos + proto
        if row["Test"] == "kills":
            calls += "".join(f"  if (!({k})) return 1;\n" for k in checks)
        elif row["Test"] == "reaches":
            calls += f"  (void){call};\n"
        expect.append((i, row, want, probed))
    proj = project(f"m-{profile}-{compiler}", {src_name: src, test_name: protos + "int main(void) {\n" + calls + "  return 0;\n}\n"})
    return proj, src_name, f"{cc} -O1 {src_name} {test_name} -o t", expect


def judged(m):
    return m["verdict"] if m["verdict"] in ("killed", "non-viable") else "alive"


def verdicts(rep):
    assert rep["summary"]["incomplete"] == 0, rep["summary"]
    # rebuilding the source makes no margins (tests/cli_source_margin.py)
    return {m["id"]: judged(m) for m in rep["findings"] if m["rule"] != "comparison-margin"}


def assert_parity(probe, source):
    p, s = verdicts(probe), verdicts(source)
    odd = {k for k in p.keys() | s.keys() if p.get(k) != s.get(k)}
    assert not odd, [(m["fn"], m["rule"], m["original"], m["replacement"], m["verdict"], m["probe_eligible"])
                     for r in (probe, source) for m in r["findings"] if m["id"] in odd]


def check_group(key, members):
    profile, compiler = key
    proj, src, build, expect = group_project(key, members)
    # rules of --full that would only add endless loops
    flags = {"targeted": [], "logic": ["--mutators", "logic"], "full": ["--full"], "source_only": ["--source-only"]}[profile]
    if profile in ("full", "source_only"):
        for rule in ("inc-dec", "condition-const", "loop-control", "statement-remove", "return-value"):
            flags += ["--exclude-rule", rule]
    rep, _ = analyze(proj, src, build, flags)
    for i, row, want, probed in expect:
        ctx = (row, [(m["rule"], m["original"], m["replacement"], m["verdict"], m["probe_eligible"]) for m in by_fn(rep, f"f{i}")])
        found = by_fn(rep, f"f{i}")
        got = {(m["rule"], m["original"], m["replacement"]) for m in found}
        new = {g for g in got if g[0] not in COMPARISONS or g in want}
        if profile in ("targeted", "logic"):
            assert new == want, ctx
        else:
            assert want <= got, ctx
            if row["Place"] in ("const_ctx", "macro"):
                assert not [g for g in new if g[0] in SWITCHED], ctx
        for m in found:
            if (m["rule"], m["original"], m["replacement"]) not in want:
                continue
            if profile != "source_only":
                assert m["probe_eligible"] == probed, ctx
            if row["Test"] == "kills":
                assert m["verdict"] == "killed", ctx
            elif row["Test"] == "reaches":
                assert m["verdict"] not in ("killed", "unreached"), ctx
            elif probed and profile != "source_only":
                assert m["verdict"] == "unreached", ctx
            else:
                assert m["verdict"] != "killed", ctx
    if profile == "targeted":
        again, _ = analyze(proj, src, build, ["--source-only", "--mutators", "targeted"])
        assert again["summary"]["probe_replays"] == 0, again["summary"]
        assert_parity(rep, again)
    return len(expect)


# ---- 2. parity over types, places and values ----

def parity():
    types = ["signed char", "unsigned short", "int", "unsigned", "long", "unsigned long long", "float", "double"]
    pairs = [(a, b) for k, a in enumerate(types) for b in (types[(k + 1) % 8], types[(k + 3) % 8])]
    ops, src, test = "+-*/%", "", ""
    for n, (a, b) in enumerate(pairs):
        floating = "float" in (a, b) or "double" in (a, b)
        op = ops[n % (4 if floating else 5)]
        # sizeof and the arithmetic conversions of the result have to stay as they are
        src += f"double v{n}({a} x, {b} y) {{ return (double)(x {op} y) + (double)sizeof(x {op} y); }}\n"
        test += f"  sum += v{n}(({a})-7, ({b})3) * {n + 1};\n  sum += v{n}(({a})100, ({b})9) * {n + 2};\n"
    src += r"""
#include <stddef.h>
struct node { int v; struct node *next; };
int length(const struct node *p) { int n = 0; while (p) { n = n + 1; p = p->next; } return n; }
int at(const struct node *p, int i) { if (p == NULL || i < 0) return -1; return i == 0 ? p->v : at(p->next, i - 1); }
int opened(int fd) { if (fd == 0) return -1; if (!(fd % 2)) return -2; return fd * 4; }
int least(int a, int b) { return a < b ? a : b; }
int each(const int *a, int n) { int s = 0; for (int i = 0; i < n; i++) { if (!a[i]) continue; s += a[i] - 1; } return s; }
int side(int *i, int *j) { return (*i)++ * 3 + (*j)++ + 2; }
"""
    protos = "".join(f"double v{n}({a}, {b});\n" for n, (a, b) in enumerate(pairs))
    # the reference value comes from the plain program, not from this script
    main = f"""#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
struct node {{ int v; struct node *next; }};
{protos}int length(const struct node *); int at(const struct node *, int); int opened(int); int least(int, int);
int each(const int *, int); int side(int *, int *);
int main(int argc, char **argv) {{
  double sum = 0;
{test}  struct node b = {{5, 0}}, a = {{4, &b}};
  int list[4] = {{3, 0, 2, 9}}, i = 4, j = 1;
  if (argc < 2) {{ printf("%.17g\\n", sum); return 0; }}
  if (sum != strtod(argv[1], 0)) return 1;
  if (length(&a) != 2 || at(&a, 1) != 5 || at(NULL, 0) != -1 || opened(3) != 12 || opened(0) != -1) return 2;
  if (least(1, 2) != 1 || each(list, 3) != 3) return 3;
  if (side(&i, &j) != 15 || i != 5 || j != 2) return 4; /* each operand once */
  return 0;
}}
"""
    proj = project("parity", {"f.c": src, "t.c": main})
    cc = os.environ.get("TMT_REAL_CC", "cc")
    subprocess.run([cc, "-std=c11", "-O1", "f.c", "t.c", "-o", "ref"], cwd=proj, check=True)
    value = subprocess.run(["./ref"], cwd=proj, check=True, capture_output=True, text=True).stdout.strip()
    # rebuilding differs from the probe by design where a value is undefined: none of these is
    out = {}
    for name, extra in (("probe", []), ("source", ["--source-only", "--mutators", "targeted"])):
        rep, _ = run_tmtc(proj, ["analyze", "--build-cmd", "$CC -std=c11 -O1 f.c t.c -o t", "--test-cmd", f"./t {value}", *extra, "f.c"])
        out[name] = rep
    assert_parity(out["probe"], out["source"])
    sums = [m for m in out["probe"]["findings"] if m["fn"].startswith("v")]
    whole = [n for n, pair in enumerate(pairs) if not {"float", "double"} & set(pair)]
    assert {m["fn"].split("(")[0] for m in sums if m["probe_eligible"]} == {f"v{n}" for n in whole} and len(whole) >= 8, sums
    assert out["probe"]["summary"]["probe_replays"] > 30 > out["probe"]["summary"]["source_replays"], out["probe"]["summary"]
    assert out["source"]["summary"]["probe_replays"] == 0, out["source"]["summary"]
    assert set(verdicts(out["probe"]).values()) == {"killed", "alive"}


# ---- 3. single cases ----

def short_circuit():
    """The right operand of && and || runs only where the source runs it, in the baseline and under a mutant."""
    proj = project("short", {"f.c": """#include <stddef.h>
extern int calls;
int right(int v) { calls++; return v; }
int both(const int *p) { return p && *p == 3; }
int none(const int *p) { return p == NULL || *p == 3; }
int count_and(int a, int b) { return a && right(b); }
int count_or(int a, int b) { return a || right(b); }
int operands(int a) { return right(a) + right(1); }
int guard(int a) { if (right(a)) return 1; return 0; }
int bang(int a) { return !right(a); }
""", "t.c": """int calls; int both(const int *); int none(const int *); int count_and(int, int); int count_or(int, int);
int operands(int); int guard(int); int bang(int);
int main(void) {
  int three = 3;
  if (both(0) || !both(&three) || !none(0) || !none(&three)) return 1;
  if (count_and(0, 1) || calls != 0) return 2;
  if (!count_or(1, 0) || calls != 0) return 3;
  if (!count_and(1, 1) || calls != 1) return 4;
  if (operands(4) != 5 || calls != 3) return 5;
  if (guard(1) != 1 || calls != 4 || bang(1) || calls != 5) return 6;
  return 0;
}
"""})
    # without the optimizer, which may assume that a mutant's *NULL never happens
    build = "$CC -std=c11 -O0 f.c t.c -o t"
    probe, _ = analyze(proj, build=build)
    source, _ = analyze(proj, build=build, args=["--source-only", "--mutators", "targeted"])
    assert_parity(probe, source)
    assert probe["summary"]["source_replays"] == 0, probe["summary"]
    for fn, old, new in (("both", "p && *p == 3", "(p || *p == 3)"), ("none", "p == NULL || *p == 3", "((p == NULL) && (*p == 3))"),
                         ("count_and", "a && right(b)", "(a || right(b))"), ("count_or", "a || right(b)", "((a) && (right(b)))"),
                         ("operands", "right(a) + right(1)", "right(a) - right(1)"), ("guard", "right(a)", "((right(a)) && 0)"),
                         ("bang", "!right(a)", "(!!(right(a)))")):
        hit = [m for m in by_fn(probe, fn) if (m["original"], m["replacement"]) == (old, new)]
        assert len(hit) == 1 and hit[0]["verdict"] == "killed" and hit[0]["probe_eligible"], (fn, by_fn(probe, fn))


def constants():
    """Where the compiler needs a constant, and where the mutant would be the same, nothing is made; all of it compiles."""
    proj = project("constants", {"f.c": """#include <stddef.h>
_Static_assert(2 + 3 == 5 && !0, "sum");
enum { N = 4 * 2, M = !0 };
static int table[N - 1];
static const int start = 6 / 2;
struct bits { unsigned a : 1 + 2; };
int constant(int x) {
  static int s = 7 - 3;
  int fixed[3 * 2] = { [1 + 1] = 5 };
  switch (x) { case 2 + 5: return fixed[2] + s; case N * 3: return table[0] + start; }
  return sizeof(char[2 + 2]) > 3;
}
int same(int x) { return (x + 0) - 0 + (x * 1) / 1; }
int zero(int x) { return x * 0; }
char *pointer(char *p, int n) { return p + n; }
char *before(char *p, int n) { p += n; return p - n; }
ptrdiff_t distance(const char *a, const char *b) { return a - b; }
""", "t.c": """#include <stddef.h>
int constant(int); int same(int); int zero(int); char *pointer(char *, int); char *before(char *, int);
ptrdiff_t distance(const char *, const char *);
int main(void) { char b[8]; return constant(7) != 9 || same(2) != 4 || zero(3) || pointer(b, 2) != b + 2 || before(b, 1) != b ||
                        distance(b + 3, b) != 3; }
"""})
    rep, _ = analyze(proj)
    # the sums of run-time values only
    assert [(m["original"], m["replacement"]) for m in rep["findings"] if m["fn"] == "constant" and m["rule"] == "arithmetic-op"] == \
        [("fixed[2] + s", "fixed[2] - s"), ("table[0] + start", "table[0] - start")], by_fn(rep, "constant")
    assert [m["original"] for m in by_fn(rep, "same")] == ["(x + 0) - 0 + (x * 1) / 1"], by_fn(rep, "same")
    for fn in ("zero", "pointer", "before", "distance"):
        assert not by_fn(rep, fn), by_fn(rep, fn)
    assert rep["summary"]["non_viable"] == 0, rep["summary"]


def unreached_and_unchanged():
    """An unreached mutant is never run; one that was reached and never changed a value is an input gap."""
    proj = project("reach", {"f.c": """int used(int a, int b) { return a + b; }
int unused(int a, int b) { if (!a) return 0; if (b) return a * b; return a && b; }
int same(int a, int b) { return a + b; }
int never(int a) { if (a) return 5; return 1; }
""", "t.c": """int used(int, int); int same(int, int); int never(int);
int main(void) { return used(2, 3) != 5 || same(4, 0) != 4 || never(0) != 1; }
"""})
    log = os.path.join(proj, "runs.log")
    rep, _ = run_tmtc(proj, ["analyze", "--build-cmd", "$CC -std=c11 f.c t.c -o t", "--test-cmd",
                             "echo \"${TMT_C_MUTANT:-none}\" >> runs.log; ./t", "f.c"])
    lost = by_fn(rep, "unused")
    assert len(lost) >= 7 and all(m["verdict"] == "unreached" for m in lost), lost
    assert [m["verdict"] for m in by_fn(rep, "same")] == ["input-gap"], by_fn(rep, "same")
    skip = [m for m in by_fn(rep, "never") if m["rule"] == "guard-outcome"]
    assert [m["verdict"] for m in skip] == ["input-gap"], skip
    with open(log) as f:
        runs = [x.strip() for x in f if x.strip() != "none"]
    reached = [m for m in rep["findings"] if m["verdict"] != "unreached"]
    assert len(runs) == len(set(runs)) == len(reached) == 4, (runs, rep["findings"])
    assert rep["summary"]["unreached"] == len(lost), rep["summary"]


def comparisons_only():
    proj = project("narrow", {"f.c": """#include <stddef.h>
int f(const char *p, int a, int b) { if (p == NULL || a > 10) return 0; if (!b) return a + b; return a * b; }
"""})
    only, _ = run_tmtc(proj, ["list", *[x for r in COMPARISONS for x in ("--rule", r)], "f.c"])
    whole, _ = run_tmtc(proj, ["list", "f.c"])
    rules = sorted({m["rule"] for m in whole["findings"]} - set(COMPARISONS))
    assert rules == ["arithmetic-op", "guard-outcome", "logical-op", "logical-operand", "unary-op"], rules
    rest, _ = run_tmtc(proj, ["list", *[x for r in rules for x in ("--exclude-rule", r)], "f.c"])
    want = {m["id"] for m in whole["findings"] if m["rule"] in COMPARISONS}
    assert want == {m["id"] for m in only["findings"]} == {m["id"] for m in rest["findings"]} and len(want) >= 3, whole["findings"]
    text = subprocess.run([tmtc, "--list-rules"], capture_output=True, text=True, check=True).stdout
    assert "Comparisons only: " + " ".join(f"--rule {r}" for r in COMPARISONS) in text, text
    names = {line.split()[1]: line.split()[2] for line in text.splitlines() if line.strip()[:1].isdigit()}
    assert len(names) == 20 and {n for n, w in names.items() if w == "targeted"} == set(COMPARISONS) | set(rules) | {"condition-negate"}, names


def cxx():
    """Classes with operators, templates, constexpr functions and references keep compiling, and keep their values."""
    code = """struct V { int x; V operator+(const V &o) const { return V{x + o.x}; } explicit operator bool() const { return x != 0; }
  bool operator!() const { return x == 0; } };
template <typename T> T twice(T a) { return a + a; }
constexpr int sum(int a, int b) { return a + b; }
static_assert(sum(2, 3) == 5, "sum");
inline int vec(int a, int b) { V v = V{a} + V{b}; if (v) return v.x; return -1; }
inline int klass(int a) { V v{a}; if (!v) return 1; return twice(a); }
inline int ref(int &a, const int &b) { return a - b; }
inline int arr() { int t[sum(1, 2)] = {1, 2, 3}; return t[0] + t[2]; }
"""
    main = """int main() { int a = 5; return vec(2, 3) != 5 || vec(0, 0) != -1 || klass(0) != 1 || klass(2) != 4 || ref(a, 2) != 3 || arr() != 4; }
"""
    # a header is judged by rebuilding (whatever the rule), a source built as C++ by switching
    for name, files, build, switched in (("header", {"f.hpp": code, "t.cpp": '#include "f.hpp"\n' + main}, "t.cpp", False),
                                         ("source", {"f.c": code + main}, "-x c++ f.c", True)):
        proj, src = project("cxx-" + name, files), next(iter(files))
        rep, _ = analyze(proj, src, f"$CXX -std=c++17 {build} -o t")
        assert_parity(rep, analyze(proj, src, f"$CXX -std=c++17 {build} -o t", ["--source-only", "--mutators", "targeted"])[0])
        assert not [m for m in by_fn(rep, "sum") if m["probe_eligible"]], by_fn(rep, "sum")
        ref = [(m["verdict"], m["probe_eligible"]) for m in by_fn(rep, "ref")]
        assert ref == [("killed", switched)], by_fn(rep, "ref")


def rebuilt_like_probed(proj, src, build, args=(), env=None):
    """The report of the instrumented build, whose verdicts have to be those of rebuilding for each mutant"""
    # Keep the test driver outside the mutation target, including when the C++ fixture shares a TU.
    with open(os.path.join(proj, src)) as f:
        lines = next((i for i, line in enumerate(f) if line.startswith("int main(")), None)
    if lines:
        args = [*args, "--lines", f"{src}:1-{lines}"]
    rep, err = analyze(proj, src, build, args, env)
    assert_parity(rep, analyze(proj, src, build, ["--source-only", "--mutators", "targeted", *args], env)[0])
    return rep, err


def cxx_operators():
    """What may call an operator, or turns into a truth value by a conversion, keeps its operators: no probe, and rebuilt
    sources that ask what the source asks."""
    proj = project("cxx-operators", {"f.c": """struct Odd { int x; explicit operator bool() const { return x != 0; } bool operator!() const { return true; } };
inline int odd(int a, int b) { Odd o{a}, q{b}; if (o) return 1; if (q && b) return 2; if (b || q) return 3; return 4; }
template <typename T> bool all(T a, T b) { return a && b; }
struct Stop { bool operator&&(int) const { return true; } explicit operator bool() const { return true; } };
int stop(Stop s) { if (s) return 1; return 0; }
/* unary + is what a probe would copy an operand with */
struct Plus { int x; operator int() const { return x; } int operator+() const { return x + 100; } };
inline int plus(int a, int b) { Plus p{a}, q{b}; return p + q; }
enum Color { red = 1, blue = 2 };
inline int operator+(Color) { return 1000; }
inline int color(Color a, Color b) { return a * b; }
/* && and || of a class are calls: both sides run, and no mutant is made of them */
struct Both { int x; };
inline bool operator&&(const Both &a, const Both &b) { return a.x + b.x > 3; }
inline int both(int a, int b) { Both p{a}, q{b}; return (p && q) ? 1 : 0; }
template <typename T> T scale(T a, T b) { return a * b; }
int main() {
  if (!stop(Stop{})) return 5;
  if (odd(1, 0) != 1 || odd(0, 1) != 2 || odd(0, 0) != 4) return 1;
  if (plus(6, 3) != 9 || color(blue, blue) != 4) return 2;
  if (!both(0, 4) || both(1, 2)) return 3;
  if (!all(Odd{1}, Odd{2}) || all(1, 0) || !all(1, 2) || scale(3, 2) != 6) return 4;
  return 0;
}
"""})
    rep, _ = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -x c++ f.c -o t")
    skip = [m for m in by_fn(rep, "stop") if m["rule"] == "guard-outcome"]
    assert len(skip) == 1 and not skip[0]["probe_eligible"] and skip[0]["verdict"] == "killed", skip
    guards = [m for m in by_fn(rep, "odd") if m["rule"] in ("condition-negate", "guard-outcome") and m["original"] == "o"]
    assert [m["verdict"] for m in guards] == ["killed"] * 2, by_fn(rep, "odd")
    for fn, old in (("odd", "q && b"), ("odd", "b || q"), ("plus", "p + q"), ("color", "a * b"), ("all", "a && b"), ("scale", "a * b")):
        hit = [m for m in by_fn(rep, fn) if m["original"] == old and m["rule"] != "guard-outcome"]
        assert len(hit) == (3 if fn in ("odd", "all") else 1), (fn, hit)
        assert all(not m["probe_eligible"] and m["verdict"] in ("killed", "source-survivor") for m in hit), (fn, hit)
    of_values = [m for m in rep["findings"] if m["fn"].split("(")[0] in ("odd", "plus", "color", "all", "scale")]
    assert of_values and not [m for m in of_values if m["probe_eligible"] and m["rule"] not in COMPARISONS + ["guard-outcome", "condition-negate"]], of_values
    assert not [m for m in guards if m["probe_eligible"]], guards
    assert not [m for m in by_fn(rep, "both") if m["rule"].startswith("logical")], by_fn(rep, "both")


def cxx_types():
    """The type of a comparison, of && and ||, and of a sum stays: overloads, auto, decltype and references see it."""
    proj = project("cxx-types", {"f.c": """#include <type_traits>
int pick(bool) { return 1; }
int pick(int) { return 2; }
int pick(long) { return 3; }
template <typename T> int width(T) { return std::is_same<T, bool>::value ? 1 : 0; }
int logic(int a, int b) { return pick(a && b) * 10 + pick(a || b); }
int order(int a, int b) { return pick(a < b) * 10 + pick(a == b); }
int turn(int a) { return pick(!a); }
int sums(int a, long b, char c) { return pick(a + a) * 100 + pick(a * b) * 10 + pick(c - c); }
int deduced(int a, int b) { auto x = a && b; auto y = a > b; return width(x) + width(y) + (std::is_same<decltype(a || b), bool>::value ? 1 : 0); }
int main() {
  return logic(1, 1) != 11 || order(1, 2) != 11 || turn(0) != 1 || sums(1, 2, 'a') != 232 || deduced(1, 0) != 3;
}
"""})
    rep, _ = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -x c++ f.c -o t")
    for fn in ("logic", "order", "turn", "sums"):
        assert by_fn(rep, fn) and all(m["probe_eligible"] for m in by_fn(rep, fn)), (fn, by_fn(rep, fn))


def lifetimes():
    """What an operand makes lives to the end of the statement, as in the source: compound literals, temporaries."""
    c = project("lifetime-c", {"f.c": """int keep(int a) { const int fallback[] = {0, 0}; const int *p = fallback; return (p = (const int[]){a, 7}) && p[1] == 7 && *p; }
int sum(int a) { const int *p; int v = *(p = (const int[]){a, 7}) + 1; return v + p[1]; }
int plain(int a, int b) { return a && b; }
""", "t.c": """int keep(int); int sum(int); int plain(int, int);
int main(void) { return keep(1) != 1 || keep(0) || sum(2) != 10 || !plain(1, 2) || plain(0, 1); }
"""})
    rep, err = rebuilt_like_probed(c, "f.c", "$CC -std=c11 -O1 -w f.c t.c -o t")
    literal = [m for m in rep["findings"] if "int[]" in m["original"]]
    assert len(literal) >= 5 and not [m for m in literal if m["probe_eligible"]], rep["findings"]
    assert "temporary-lifetime" in err, err
    assert by_fn(rep, "plain") and all(m["probe_eligible"] for m in by_fn(rep, "plain")), by_fn(rep, "plain")
    cxx = project("lifetime-cxx", {"f.c": """#include <cstring>
#include <string>
static char trace[64];
static void note(char c) { size_t n = std::strlen(trace); trace[n] = c; trace[n + 1] = 0; }
struct Guard { char c; explicit Guard(char x) : c(x) { note(x); } ~Guard() { note((char)(c - 32)); } };
static int value(const Guard &g, int v) { return g.c ? v : 0; }
static const std::string &same(const std::string &s) { return s; }
int logic(int a) { return value(Guard('a'), a) && value(Guard('b'), a); }
int sum(int a) { return value(Guard('a'), a) + value(Guard('b'), 1); }
int text(int a) { return (int)same(std::string(40, 'x')).size() + a; }
int branch(int a) { if (value(Guard('a'), a)) return 1; return 0; }
static bool traced(const char *want) { bool ok = !std::strcmp(trace, want); trace[0] = 0; return ok; }
int main() {
  if (!logic(1) || !traced("abBA")) return 1;
  if (logic(0) || !traced("aA")) return 2;
  if (sum(3) != 4 || (std::strcmp(trace, "baAB") ? !traced("abBA") : !traced("baAB"))) return 3;
  if (text(2) != 42) return 4;
  if (!branch(1) || branch(0) || !traced("aAaA")) return 5;
  return 0;
}
"""})
    rep, _ = rebuilt_like_probed(cxx, "f.c", "$CXX -std=c++17 -x c++ f.c -o t")
    for fn in ("logic", "sum", "text"):
        assert by_fn(rep, fn) and not [m for m in by_fn(rep, fn) if m["probe_eligible"]], (fn, by_fn(rep, fn))


def floating():
    """Floating arithmetic is judged by rebuilding: the baseline rounds and raises what the source does, and a mutant
    runs its own operator only."""
    fns = """double fused(double a, double b) { return a * b + OFFSET; }
double fusedc(double a, double b, double c) { return a * b - c; }
"""
    proj = project("floating", {"f.c": """#include <fenv.h>
#define OFFSET -1.0
""" + fns + """double zero(double x) { return x + 0.0; }
double minus(double x) { return x - 0.0; }
double ratio(double x, double y) { return x / y; }
double twice(double x) { return x * 2.0; }
double byzero(double x) { return x / 0.0; }
double nought(double x) { return x * 0.0; }
double unit(double x) { return x * 1.0 + x / -1.0; }
int both(double a, double b) { return a && b; }
int under(double a, double b) { return a < b; }
""", "t.c": """#include <fenv.h>
#include <float.h>
#include <math.h>
#include <string.h>
#define OFFSET -1.0
#define fused fused_ref
#define fusedc fusedc_ref
""" + fns + """#undef fused
#undef fusedc
double fused(double, double); double fusedc(double, double, double); double zero(double); double minus(double);
double ratio(double, double); double twice(double); double byzero(double); double nought(double); double unit(double); int both(double, double); int under(double, double);
static int alike(double a, double b) { return !memcmp(&a, &b, sizeof(a)); }
int main(void) {
  volatile double e = 1.0 + DBL_EPSILON, o = 1.0 - DBL_EPSILON, z = 0.0, big = DBL_MAX;
  if (!alike(fused(e, o), fused_ref(e, o)) || !alike(fusedc(e, o, 1.0), fusedc_ref(e, o, 1.0))) return 1;
  if (!alike(zero(-z), 0.0) || !alike(minus(-z), -0.0)) return 2; /* -0.0 + 0.0 is +0.0 */
  feclearexcept(FE_ALL_EXCEPT);
  if (ratio(1.0, 2.0) != 0.5 || fetestexcept(FE_ALL_EXCEPT & ~FE_INEXACT)) return 3;
  /* Only the exception flags below can kill the two arithmetic mutants. */
  (void)twice(big / 4);
  if (fetestexcept(FE_OVERFLOW | FE_DIVBYZERO)) return 4;
  feclearexcept(FE_ALL_EXCEPT);
  (void)byzero(1.0);
  if (!fetestexcept(FE_DIVBYZERO)) return 5;
  feclearexcept(FE_ALL_EXCEPT);
  (void)twice(big);
  if (!fetestexcept(FE_OVERFLOW)) return 6;
  if (nought(3.0) != 0.0) return 7;
  return unit(3.0) != 0.0 || !both(1, 2) || both(z, 1) || !under(1, 2) || under(2, 2);
}
"""})
    for flags in ("-O0 -frounding-math", "-O2 -ffp-contract=on -frounding-math"):
        rep, err = rebuilt_like_probed(proj, "f.c", f"$CC -std=gnu11 {flags} f.c t.c -lm -o t")
        sums = [m for m in rep["findings"] if m["rule"] == "arithmetic-op"]
        assert sums and not [m for m in sums if m["probe_eligible"]] and "floating-point" in err, (sums, err)
        made = {(m["original"], m["replacement"]): m["verdict"] for m in sums}
        assert made.get(("x + 0.0", "x - 0.0")) == "killed" == made.get(("x - 0.0", "x + 0.0")), made
        assert made.get(("x / 0.0", "x * 0.0")) == "killed", made
        assert made.get(("x * 0.0", "x / 0.0")) == "killed", made  # infinite
        assert made.get(("x * 2.0", "x / 2.0")) == "killed", made
        assert not [k for k in made if k[0] in ("x * 1.0", "x / -1.0")], made
        assert all(m["probe_eligible"] for fn in ("both", "under") for m in by_fn(rep, fn)), rep["findings"]


def chains():
    """Operators without an exchange inside each other: the source grows with their number, not by its power of two."""
    long_sum = "x" + " + 0" * 40
    proj = project("chains", {"f.c": f"""int sum(int x) {{ return {long_sum}; }}
int last(int x) {{ return {long_sum} + 1; }}
int mixed(int x, int y) {{ return ((x * 1{" - 0" * 40}) + y) * -1; }}
unsigned high(unsigned u) {{ return u * -1; }}
""", "t.c": """int sum(int); int last(int); int mixed(int, int); unsigned high(unsigned);
int main(void) { return sum(3) != 3 || last(3) != 4 || mixed(2, 3) != -5 || high(2) != 4294967294u; }
"""})
    started = time.monotonic()
    rep, _ = rebuilt_like_probed(proj, "f.c", "$CC -std=c11 f.c t.c -o t")
    assert time.monotonic() - started < 600, time.monotonic() - started
    assert not by_fn(rep, "sum"), by_fn(rep, "sum")
    assert [(m["probe_eligible"], m["verdict"]) for m in by_fn(rep, "last")] == [(True, "killed")], by_fn(rep, "last")
    # x * -1 is x / -1 for an int, not for an unsigned
    assert [m["verdict"] for m in by_fn(rep, "mixed")] == ["killed"] == [m["verdict"] for m in by_fn(rep, "high")], rep["findings"]


def dead_branches():
    """A branch the compiler leaves out of the source is left out of the instrumented build: a call in it links to nothing."""
    dead = ["FEATURE && x", "FEATURE && a && x", "(0 && a) && x", "!ENABLED && a", "!(1 || a)", "!(1 || !a)", "!1", "sizeof(int) == 1 && a",
            "sizeof(int) == 1", "FEATURE == 1", "0 == 1", "0 ? a : 0", "0 ? a > 3 : 0", "0 && a > 3", "(0 && a) + 0", "(0 && a) != 0"]
    fns = "int guard(int x) { if (FEATURE && missing(x, x)) return missing(x, x); return x; }\n"
    fns += "".join(f"int d{n}(int a, int x) {{ int r = a > x; if ({cond}) r = missing(a, x); return r; }}\n" for n, cond in enumerate(dead))
    calls = " || ".join(f"d{n}(2, 1) != 1 || d{n}(1, 1) != 0" for n in range(len(dead)))
    text = f"#define FEATURE 0\n#define ENABLED 1\nint missing(int, int);\n{fns}int main(void) {{ return {calls}; }}\n"
    # /usr/bin/cc leaves out these branches without the optimizer; one it does not would stop the plain build too
    for name, build in (("c", "$CC -std=c11 -O0 -w f.c -o t"), ("cxx", "$CXX -std=c++17 -O0 -w -x c++ f.c -o t")):
        proj = project("dead-" + name, {"f.c": text})
        rep, _ = analyze(proj, build=build, args=["--lines", f"f.c:4-{4 + len(dead)}"])
        assert rep["evaluation"] == "complete", rep["summary"]
        for n in range(len(dead)):
            order = [m for m in by_fn(rep, f"d{n}") if m["original"] == "a > x"]
            assert order and all(m["probe_eligible"] for m in order), (dead[n], by_fn(rep, f"d{n}"))


def constant_functions():
    """constexpr functions are evaluated by the compiler: none of their operators is probed."""
    proj = project("constexpr", {"f.c": """constexpr bool in(int a, int lo, int hi) { return a >= lo && a < hi; }
constexpr bool out(int a, int lo, int hi) { return a < lo || !(a < hi); }
constexpr int pickone(int a, int b) { return a > b ? a + b : a * b; }
static_assert(in(3, 1, 5) && !in(5, 1, 5) && out(5, 1, 5) && pickone(3, 2) == 5, "constant");
constexpr bool fixed = 3 > 2 && 2 < 4;
int sized(int a) { char t[(3 > 2 && fixed) ? 4 : 2]; if constexpr (sizeof(int) == 4 && fixed) return a + (int)sizeof(t); else return 0; }
int main() { return !in(2, 1, 3) || in(0, 1, 3) || !out(0, 1, 3) || pickone(1, 2) != 2 || pickone(4, 2) != 6 || sized(1) != 5; }
"""})
    rep, _ = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -x c++ f.c -o t")
    inside = [m for m in rep["findings"] if m["fn"].split("(")[0] in ("in", "out", "pickone")]
    assert len(inside) >= 8 and not [m for m in inside if m["probe_eligible"]], inside


def compiled_sources(name, source, extra=()):
    """Runs the source with a compiler that keeps the instrumented copies it is given; returns (report, their text)"""
    proj = project(name, {"f.c": source})
    wrapper, seen = os.path.join(proj, "cc.sh"), os.path.join(proj, "seen.txt")
    with open(wrapper, "w") as f:
        f.write(f"#!/bin/sh\nfor a in \"$@\"; do case \"$a\" in *inst/tu_*.c) cat \"$a\" >>'{seen}' ;; esac; done\nexec /usr/bin/cc \"$@\"\n")
    os.chmod(wrapper, 0o755)
    r = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--build-cmd", "$CC f.c -o t", "--test-cmd", "./t",
                        "--lines", "f.c:1", *extra, "f.c"], capture_output=True, text=True, timeout=600, env=dict(os.environ, TMT_REAL_CC=wrapper))
    assert r.returncode in (0, 2), (r.returncode, r.stdout[-1500:], r.stderr[-1500:])
    with open(seen) as f:
        return json.loads(r.stdout), f.read()


def wanted_rules():
    """A run that leaves rules out leaves out the probes that serve them alone, and gives the others their verdicts."""
    source = """int f(int a, int b) { if (!a) return 0; if (b) return a > b && a < 9 ? a + b : a * b; return a; }
int main(void) { return f(3, 2) != 5 || f(0, 1) || f(9, 2) != 18 || f(2, 2) != 4 || f(4, 0) != 4; }
"""
    calls = lambda text: set(re.findall(r"\b(tmt_rt_gate_[a-z0-9_]+)\(", text[text.index("int f(int a"):]))
    whole, text = compiled_sources("wanted-all", source)
    assert calls(text) == {"tmt_rt_gate_i32", "tmt_rt_gate_logic_mode", "tmt_rt_gate_truth"}, calls(text)
    others = sorted({m["rule"] for m in whole["findings"]} - set(COMPARISONS))
    both = lambda flag, rules: [x for r in rules for x in (flag, r)]
    for name, extra, gates, rules in (
            ("wildcard", ["--rule", "comparison-*"], {"tmt_rt_gate_i32"}, set(COMPARISONS) - {"integer-threshold"}),
            ("only", both("--rule", COMPARISONS), {"tmt_rt_gate_i32"}, set(COMPARISONS)),
            ("except", both("--exclude-rule", others), {"tmt_rt_gate_i32"}, set(COMPARISONS)),
            ("logic", ["--rule", "logical-operand"], {"tmt_rt_gate_logic_mode"}, {"logical-operand"}),
            ("guard", ["--rule", "guard-outcome"], {"tmt_rt_gate_truth"}, {"guard-outcome"}),
            ("negate", ["--rule", "condition-negate", "--full"], {"tmt_rt_gate_truth"}, {"condition-negate"})):
        rep, text = compiled_sources("wanted-" + name, source, extra)
        assert calls(text) == gates, (name, calls(text))
        got = {m["id"]: m["verdict"] for m in rep["findings"]}
        want = {m["id"]: m["verdict"] for m in whole["findings"] if m["rule"] in rules}
        assert want and want.items() <= got.items() and (name == "negate" or got == want), (name, got, want)
        assert all(m["probe_eligible"] for m in rep["findings"] if m["id"] in want), (name, rep["findings"])


def selected_note():
    """The note about what is judged by rebuilding counts the mutants the run takes, not all of the source."""
    proj = project("selected", {"f.c": "double f(double a, double b) { return a * b + 1.0; }\nint g(int a) { return a > 3; }\n",
                                "t.c": "double f(double, double); int g(int);\nint main(void) { return f(2, 3) != 7 || g(3) || !g(4); }\n"})
    whole, err = analyze(proj)
    assert "2 mutant(s) cannot be switched" in err and "floating-point 2" in err, err
    fused, whole_g = by_fn(whole, "f"), by_fn(whole, "g")
    _, err = analyze(proj, args=["--candidate", whole_g[0]["id"]])
    assert "cannot be switched" not in err, err
    chosen = os.path.join(proj, "chosen.json")
    with open(chosen, "w") as f:
        json.dump(dict(whole, findings=[dict(fused[0], verdict="source-survivor")]), f)
    rep, err = analyze(proj, args=["--candidates-from", chosen])
    assert [m["id"] for m in rep["findings"]] == [fused[0]["id"]] and "1 mutant(s) cannot be switched" in err, (rep["findings"], err)
    # one source compiled into two objects is one mutant
    _, err = analyze(proj, build="$CC -c f.c -o a.o && $CC -DB -c f.c -o b.o && $CC a.o t.c -o t")
    assert "2 mutant(s) cannot be switched" in err, err


def parallel_slots():
    """Compiles that run at the same time: no switched operator gets a slot of those left to the comparisons."""
    proj = project("parallel", {f"u{n}.c": f"int s{n}(int a, int b) {{ return a + b > {n} ? a : ((a - b) * a) % (b + {n+1}); }}\n" for n in range(8)})
    work = os.path.join(proj, "work")
    os.makedirs(work)
    # each has 5 operators and 1 comparison; there is room for all of three of them
    env = dict(os.environ, TMT_WORK_DIR=work, TMT_PROJECT_ROOT=proj, TMT_EXPORT_MUTANTS="1",
               TMT_RUNTIME_DIR=os.path.join(os.path.dirname(os.path.realpath(tmtc)), "runtime"))
    limit = 32768
    with open(os.path.join(work, "site_counter.dat"), "w+") as counter:
        counter.write(f"{limit - 6 * 3 - 2}\n")
        counter.flush()
        fcntl.lockf(counter, fcntl.LOCK_EX)
        jobs = [subprocess.Popen([os.path.join(os.path.dirname(tmtc), "tmt-cc"), "-c", f"u{n}.c", "-o", f"u{n}.o"], cwd=proj, env=env,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) for n in range(8)]
        time.sleep(3)  # all of them wait for the lock
    out = [job.communicate(timeout=300)[0] for job in jobs]
    assert [job.returncode for job in jobs] == [0] * 8, out
    slots, full = [], 0
    for table in os.listdir(os.path.join(work, "objs")):
        if not table.endswith(".sites.tsv"):
            continue
        with open(os.path.join(work, "objs", table)) as f:
            sites = [row.split("\t") for row in f if row.startswith("SITE2\t")]
        # probe_eligible
        probed = [(int(x[1]), int(x[2])) for x in sites if int(x[1]) < 98304]
        slots += [k for k, _ in probed]
        switched = [k for k, rule in probed if rule == 9]
        assert len(probed) == 1 + len(switched) and len(switched) in (0, 5) and all(k < limit for k in switched), (table, probed)
        full += len(probed) == 6
    assert len(slots) == len(set(slots)) == full * 6 + (8 - full) and full == 3, (full, sorted(slots))
    # No room even for the comparison. Preserve the TU marker and send every site to source replay.
    with open(os.path.join(work, "site_counter.dat"), "w") as counter:
        counter.write("98304\n")
    subprocess.run([os.path.join(os.path.dirname(tmtc), "tmt-cc"), "-c", "u0.c", "-o", "u0.o"], cwd=proj, env=env, check=True)
    with open(os.path.join(work, "site_counter.dat")) as counter:
        assert int(counter.read()) == 98304
    with open(os.path.join(work, "site_counter_source.dat")) as counter:
        assert int(counter.read()) == 5 * (8 - full) + 6


def own_names():
    """Operands with the names a probe gives its temporaries: the probe takes others."""
    for name, sep in (("single", "_"), ("double", "__")):
        # one probe in each function, so the n-th has the slot n
        ops = [("l", "+"), ("q", "+"), ("v", "-"), ("m", "&&"), ("v", "||"), ("r", "&&")]
        fns = [f"int f{n}(int a, int tmt_rt_{x}{sep}{n}_) {{ return a {op} tmt_rt_{x}{sep}{n}_; }}" for n, (x, op) in enumerate(ops)]
        fns += [f"int g{n}(int tmt_rt_{x}{sep}{n + len(ops)}_, int b) {{ return tmt_rt_{x}{sep}{n + len(ops)}_ {op} b; }}" for n, (x, op) in enumerate(ops)]
        want = {"+": 9, "-": 5, "&&": 1, "||": 1}
        calls = [f"{f}{n}(7, 2) != {want[op]}" for f in "fg" for n, (_, op) in enumerate(ops)]
        calls += [f"{f}{n}({a}) != {int(op == '||')}" for f in "fg" for n, (_, op) in enumerate(ops) if len(op) == 2 for a in ("7, 0", "0, 2")]
        proj = project("own-names-" + name, {"f.c": "\n".join(fns) + "\nint main(void) { return " + " || ".join(calls) + "; }\n"})
        rep, _ = rebuilt_like_probed(proj, "f.c", "$CC -std=c11 -O1 f.c -o t")
        assert len(rep["findings"]) == 2 * (3 + 3 * 3), rep["findings"]
        assert all(m["probe_eligible"] and m["verdict"] == "killed" for m in rep["findings"]), rep["findings"]


def constant_conditions():
    """The condition of if constexpr is the compiler's, also where it hangs on a template's parameter: no probe in it,
    and those of the branches stay."""
    proj = project("if-constexpr", {"f.c": """#define CE constexpr
template <int N> int above(int a) { if constexpr (N > 2) return a > 1; else return a < 1; }
template <typename T> int small(T a) { if constexpr (!(sizeof(T) > 4)) { return a > 1 ? 4 : 0; } return a > 2 ? 8 : 0; }
template <int N> int range(int a) { if /* ) */ constexpr ((N) > 1 && N < 5) /* in ( */ { return a + 1; } else { return a - 1; } }
template <int N> int twice(int a) { if constexpr (constexpr int k = N * 2; k > 4) return a * 2; return a * 3; }
template <int N> int named(int a) { if CE (N > 2) return a > 1; return a < 1; }
int plain(int a) { if (a > 2) return 1; return 0; }
int main() {
  if (above<3>(2) != 1 || above<3>(1) != 0 || above<2>(0) != 1 || above<2>(1) != 0) return 1;
  if (small(2) != 4 || small(1) != 0 || small(3L) != 8 || small(2L) != 0) return 2;
  if (range<2>(4) != 5 || range<4>(4) != 5 || range<1>(4) != 3 || range<5>(4) != 3) return 3;
  if (twice<3>(4) != 8 || twice<2>(4) != 12) return 4;
  if (named<3>(2) != 1 || named<3>(1) != 0 || named<2>(0) != 1 || named<2>(1) != 0) return 5;
  return plain(3) != 1 || plain(2) != 0;
}
"""})
    rep, err = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -x c++ f.c -o t")
    assert "probe-not-compiled" not in err, err
    of = lambda fn, *old: [m for m in by_fn(rep, fn) if m["original"] in old]
    for fn, *old in (("above", "N > 2"), ("small", "sizeof(T) > 4", "!(sizeof(T) > 4)"), ("range", "(N) > 1 && N < 5", "(N) > 1", "N < 5"),
                     ("twice", "k > 4", "N * 2"), ("named", "N > 2")):
        inside = of(fn, *old)
        assert inside and not [m for m in inside if m["probe_eligible"]], (fn, by_fn(rep, fn))
    for fn, *old in (("above", "a > 1", "a < 1"), ("small", "a > 1", "a > 2"), ("range", "a + 1", "a - 1"), ("named", "a > 1", "a < 1"), ("plain", "a > 2")):
        body = of(fn, *old)
        assert body and all(m["probe_eligible"] for m in body), (fn, by_fn(rep, fn))


HIDDEN_CONSTEXPR = """#define CE constexpr
CE bool f(int x) { return x > 0; }
static_assert(f(1), "");
int least(int a, int b) { return a < b ? a : b; }
int line(int a, int b) { return a < b ? __LINE__ : 0; }
int main() { return !f(1) || f(0) || least(1, 2) != 1 || least(4, 3) != 3 || line(1, 9) != 5 || line(9, 1) != 0; }
"""


def hidden_constexpr(name="hidden-constexpr", env=None):
    """constexpr from a macro shows in the compiler's refusal alone: the comparisons lose their probes too, the unit is
    judged by rebuilding, and none of its mutants is lost."""
    proj = project(name, {"f.c": HIDDEN_CONSTEXPR})
    rep, err = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -x c++ f.c -o t", env=env)
    assert rep["evaluation"] == "complete" and "probe-not-compiled" in err, (rep["summary"], err)
    assert not [m for m in rep["findings"] if m["probe_eligible"]], rep["findings"]
    f = by_fn(rep, "f")
    assert {m["rule"] for m in f} == {"comparison-boundary", "comparison-negation", "integer-threshold"}, f
    margins = lambda fn: [m["verdict"] for m in by_fn(rep, fn) if m["rule"] == "comparison-margin"]
    # least(1, 2) and least(4, 3) stay what they are at +-1; line() tells a rewrite that moves the lines (killed)
    assert margins("least") == ["killed", "source-survivor"] or margins("least") == ["source-survivor"] * 2, by_fn(rep, "least")
    assert margins("line") == ["source-survivor"] * 2, by_fn(rep, "line")


def gnu_margins():
    """GCC takes no __auto_type in C++: a margin is rebuilt there all the same, from constexpr functions too."""
    gxx = gnu_cxx()
    if not gxx:
        assert sys.platform == "darwin", "no g++ on this system"
        print("[cli] gnu_margins skipped: no GCC g++ on the path")
        return
    hidden_constexpr("hidden-constexpr-gnu", {"TMT_REAL_CXX": gxx})
    constant_margins("constant-margins-gnu", {"TMT_REAL_CXX": gxx})


def constant_margins(name="constant-margins", env=None):
    """A comparison the compiler may decide keeps its margins on a variable bound: rebuilt, not left out without a word."""
    proj = project(name, {"f.c": """constexpr bool below(int a, int b) { return a < b; }
constexpr unsigned most(unsigned a, unsigned b) { return a >= b ? a : b; }
template <int N, int M> int chosen() { if constexpr (N < M) return 1; else return 2; }
int main() { return !below(1, 2) || below(2, 2) || most(1, 4) != 4 || most(4, 1) != 4 || chosen<1, 2>() != 1 || chosen<2, 2>() != 2; }
"""})
    build = "$CXX -std=c++17 -x c++ f.c -o t"
    rep, err = rebuilt_like_probed(proj, "f.c", build, env=env)
    margins = lambda report, fn: {m["id"]: (m["probe_eligible"], m["verdict"]) for m in by_fn(report, fn) if m["rule"] == "comparison-margin"}
    assert list(margins(rep, "below").values()) == [(False, "killed")] * 2, by_fn(rep, "below")
    assert list(margins(rep, "most").values()) == [(False, "source-survivor")] * 2, by_fn(rep, "most")
    assert len(margins(rep, "chosen")) == 2 and {v for _, v in margins(rep, "chosen").values()} <= {"killed", "non-viable"}, by_fn(rep, "chosen")
    assert "const-expr" in err, err
    alone, _ = analyze(proj, "f.c", build, ["--source-only", "--rule", "comparison-margin", "--lines", "f.c:1-3"], env)
    for fn in ("below", "most", "chosen"):
        assert margins(alone, fn) == margins(rep, fn), (fn, by_fn(alone, fn))


def init_statements():
    """if (init; condition): the condition is the second one, and what stands before it is no condition."""
    proj = project("if-init", {"f.c": """int calls;
void init() { calls++; }
int step(int n, bool on) { if (n++; on) return 7; return n; }
int none(bool on) { if (init(); on) return 7; return calls; }
int decl(int n) { if (int k = n * 2; k) { return k; } return -1; }
int empty(bool on) { if (; on) return 7; return 1; }
int other(int n, bool on) { if (n++ /* ) */ ; /* ; */ on) n += 10; else n += 20; return n; }
int bound(int n) { if (n--; int k = n) return k; return -1; }
int inner(int n, bool on) { if ([&] { n++; }(); on) return 7; else return n; }
int plain(int n, bool on) { if (on) // n++;
    init(); else n = 3;
  if (on) ; else n++;
  return n; }
int main() {
  if (step(1, true) != 7 || step(1, false) != 2 || none(true) != 7 || none(false) != 2) return 1;
  if (decl(2) != 4 || decl(0) != -1 || empty(true) != 7 || empty(false) != 1) return 2;
  if (other(1, true) != 12 || other(1, false) != 22 || bound(3) != 2 || bound(1) != -1) return 3;
  if (inner(1, true) != 7 || inner(1, false) != 2) return 4;
  return plain(1, true) != 1 || calls != 3 || plain(1, false) != 4;
}
"""})
    rep, err = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -x c++ f.c -o t")
    assert "probe-not-compiled" not in err, err
    truth = lambda fn: sorted((m["rule"], m["original"], m["verdict"], m["probe_eligible"]) for m in by_fn(rep, fn)
                              if m["rule"] in ("condition-negate", "guard-outcome"))
    for fn, cond, guard in (("step", "on", True), ("none", "on", True), ("decl", "k", True), ("empty", "on", True), ("other", "on", False),
                            ("inner", "on", False)):
        want = [("condition-negate", cond, "killed", True)] + [("guard-outcome", cond, "killed", True)] * guard
        assert truth(fn) == want, (fn, truth(fn))
    assert truth("bound") == [], truth("bound")
    assert truth("plain") == [("condition-negate", "on", "killed", True)] * 2, truth("plain")
    full, _ = analyze(proj, build="$CXX -std=c++17 -x c++ f.c -o t", args=["--full", "--rule", "condition-const", "--rule", "inc-dec", "--lines", "f.c:3"])
    assert sorted((m["rule"], m["original"]) for m in full["findings"]) == [("condition-const", "on")] * 2 + [("inc-dec", "n++")], full["findings"]


def constant_p():
    """What __builtin_constant_p asks about stays as it is written: a probe there would change the answer."""
    proj = project("constant-p", {"f.c": """#define IS_CONST(x) __builtin_constant_p(x)
int sum(void) { int x = 3; return __builtin_constant_p(x + 1); }
int logic(void) { int x = 3; return __builtin_constant_p(x > 2 && x != 7); }
int wrapped(void) { int x = 3; return IS_CONST(x > 2 && x != 7); }
int bang(void) { int x = 3; return __builtin_constant_p(!x) ? 4 : 5; }
#include <stdbool.h>
int literal(int a) { return __builtin_constant_p(true) && a; }
int beside(int a) { return __builtin_constant_p(a * 2) ? a + 9 : a + 1; }
""", "t.c": """int sum(void); int logic(void); int wrapped(void); int bang(void); int literal(int); int beside(int);
int main(int argc, char **argv) { (void)argv; return sum() != 1 || logic() != 1 || wrapped() != 1 || bang() != 4 || !literal(argc) || literal(0) || beside(argc) != 2; }
"""})
    rep, _ = rebuilt_like_probed(proj, "f.c", "$CC -std=c11 -O2 f.c t.c -o t")
    assert rep["evaluation"] == "complete", rep["summary"]
    asked = [m for fn in ("sum", "logic", "wrapped", "bang", "beside") for m in by_fn(rep, fn)
             if m["original"] not in ("a + 9", "a + 1") and not m["original"].startswith("__builtin")]
    assert {m["rule"] for m in asked} >= {"arithmetic-op", "logical-op", "unary-op"}, asked
    assert {"x + 1", "!x", "a * 2"} <= {m["original"] for m in asked}, asked
    assert not [m for m in asked if m["probe_eligible"]], asked
    listed, _ = run_tmtc(proj, ["list", "--full", "--lines", "f.c:7", "f.c"])
    assert ("condition-negate", "true", "false") in {(m["rule"], m["original"], m["replacement"]) for m in listed["findings"]}, listed["findings"]
    beside = [m for m in by_fn(rep, "beside") if m["original"] in ("a + 9", "a + 1")]
    assert len(beside) == 2 and all(m["probe_eligible"] for m in beside), beside


def identities():
    """x + 0 and the like lose their exchange only where the operator is the language's own and the constant exact."""
    proj = project("identities", {"f.c": """struct odd { int v; operator int() const { return 4; } };
int operator-(const odd &, int) { return 9; }
int operator/(const odd &, int) { return 8; }
enum side { left = 4 };
int operator-(side, int) { return 6; }
int added(odd x) { return x + 0; }
int scaled(odd x) { return x * 1; }
int turned(side x) { return x + 0; }
template <typename T> int any(T x) { return x + 0; }
int plain(int x) { return (x + 0) * 1; }
double real(double x) { return x * 1.0; }
char *at(char *p) { return p + 0; }
int main() { char b[2]; return added(odd{1}) != 4 || scaled(odd{1}) != 4 || turned(left) != 4 || any(odd{1}) != 4 || plain(3) != 3 || real(2) != 2 || at(b) != b; }
"""})
    rep, _ = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -x c++ f.c -o t")
    made = {fn: [(m["original"], m["replacement"], m["verdict"], m["probe_eligible"]) for m in by_fn(rep, fn)] for fn in
            ("added", "scaled", "turned", "any", "plain", "real", "at")}
    assert made == {"added": [("x + 0", "x - 0", "killed", False)], "scaled": [("x * 1", "x / 1", "killed", False)],
                    "turned": [("x + 0", "x - 0", "killed", False)], "any": [("x + 0", "x - 0", "killed", False)],
                    "plain": [], "real": [], "at": []}, made
    full, _ = analyze(proj, build="$CXX -std=c++17 -x c++ f.c -o t", args=["--full", "--rule", "arithmetic-op", "--lines", "f.c:10-12"])
    assert {m["replacement"] for m in full["findings"]} <= {"(x)", "(p)"}, full["findings"]
    # x86-64's long double holds more than a double: 0x1.000000000000001p0L is not 1
    wide = project("identities-wide", {"f.c": """long double off(long double x) { return x * 0x1.000000000000001p0L; }
long double low(long double x) { return x / 0x0.fffffffffffffffp0L; }
"""})
    rep, _ = run_tmtc(wide, ["list", "--parse-arg", "--target=x86_64-unknown-linux-gnu", "f.c"])
    assert sorted(m["fn"].split("(")[0] for m in rep["findings"]) == ["low", "off"], rep["findings"]


def hidden_names():
    """Names that only the compiler sees (a line continued inside one, a macro of a header) are not those of a probe."""
    splice = "tmt_\\\nrt_"
    proj = project("hidden-names", {"names.h": """extern int tmt_rt_v_0_;
enum { tmt_rt_r__1_ = 0 };
#define FLAG tmt_rt_v_0_
#define PASTE(a, b) a##b
#define ZERO PASTE(tmt_rt_r_, _1_)
#define tmt_rt_m_2_ 5
""", "f.c": f"""#include "names.h"
int flag(int a) {{ return a && (FLAG); }}
int zero(int a) {{ return a || (ZERO); }}
int named(int a, int b) {{ return a && b; }}
int spliced(int a, int {splice}l_3_) {{ return a + {splice}l_3_; }}
""", "t.c": """int tmt_rt_v_0_; int flag(int); int zero(int); int named(int, int); int spliced(int, int);
int main(void) {
  if (flag(1) || flag(0)) return 1;
  tmt_rt_v_0_ = 1;
  if (!flag(1) || flag(0) || zero(0) || !zero(2) || !named(1, 2) || named(0, 1) || named(1, 0)) return 2;
  return spliced(7, 2) != 9;
}
"""})
    rep, err = rebuilt_like_probed(proj, "f.c", "$CC -std=c11 -O1 f.c t.c -o t")
    assert rep["evaluation"] == "complete" and "probe-not-compiled" not in err, (rep["summary"], err)
    assert [len(by_fn(rep, fn)) for fn in ("flag", "zero", "named", "spliced")] == [3, 3, 3, 1], rep["findings"]
    assert all(m["probe_eligible"] for m in rep["findings"]), rep["findings"]


def dropped_operand():
    """--full drops the right operand also where the exchange would change nothing: x + 0 has another type than x."""
    proj = project("dropped", {"f.c": """int pick(char) { return 1; }
int pick(int) { return 2; }
int promoted(char x) { return pick(x + 0) * 10 + pick(x - 0); }
char *at(char *p, int n) { return n + p; }
int main() { char b[4]; return promoted('a') != 22 || at(b, 2) != b + 2; }
"""})
    build = "$CXX -std=c++17 -x c++ f.c -o t"
    rep, _ = analyze(proj, build=build, args=["--full", "--rule", "arithmetic-op", "--lines", "f.c:1-4"])
    made = {(m["original"], m["replacement"]): m["verdict"] for m in by_fn(rep, "promoted")}
    assert made.get(("x + 0", "(x)")) == "killed" == made.get(("x - 0", "(x)")), made
    assert ("x + 0", "x - 0") not in made and ("x - 0", "x + 0") not in made, made
    assert not by_fn(rep, "at"), by_fn(rep, "at")
    narrow, _ = analyze(proj, build=build, args=["--rule", "arithmetic-op", "--lines", "f.c:1-4"])
    assert not [m for m in by_fn(narrow, "promoted") if m["replacement"] == "(x)"], by_fn(narrow, "promoted")


def wrapping():
    """Where signed arithmetic wraps, 0 + INT_MIN is 0 - INT_MIN: the probe, which compares the exact results, is not used."""
    proj = project("wrapping", {"f.c": "int add(int a, int b) { return a + b; }\nunsigned addu(unsigned a, unsigned b) { return a + b; }\n",
                                "t.c": """#include <limits.h>
int add(int, int); unsigned addu(unsigned, unsigned);
int main(void) { return add(0, INT_MIN) != INT_MIN || addu(0, 0x80000000u) != 0x80000000u; }
"""})
    for flags, wraps in (("-fwrapv", True), ("-fno-strict-overflow", True), ("-fno-wrapv -fwrapv", True), ("-fwrapv -fno-wrapv", False), ("", False)):
        for build in (f"$CC -std=c11 -O1 {flags} f.c t.c -o t", f"$CC -std=c11 -O1 {flags} -c f.c -o f.o && $CC {flags} f.o t.c -o t"):
            rep, err = analyze(proj, build=build, args=["--rule", "arithmetic-op"])
            add, addu = by_fn(rep, "add"), by_fn(rep, "addu")
            assert [(m["probe_eligible"], m["verdict"]) for m in addu] == [(True, "input-gap")], (flags, addu)
            assert len(add) == 1 and add[0]["probe_eligible"] == (not wraps), (flags, add)
            if wraps:
                assert add[0]["verdict"] == "source-survivor" and "signed-wrap 1" in err, (flags, add, err)


def rvalue_references():
    """A number that a non-const rvalue reference is bound to lives to the end of the statement as well."""
    proj = project("rvalue", {"f.c": """#include <utility>
static int *saved;
struct Keeper { int keep(int &&v) { saved = &v; return v; } };
using Ref = int &&;
int remember(int &&v) { saved = &v; return v; }
int same(int &v) { saved = &v; return v; }
int direct(int a) { return remember(42) && *saved == a; }
int sum(int a) { return remember(42) + a; }
int pointer(int (*fn)(int &&), int a) { return fn(42) && *saved == a; }
static int (*const table[])(int &&) = {remember};
int indexed(int a) { return table[0](42) && *saved == a; }
int method(Keeper k, int a) { return k.keep(42) && *saved == a; }
int cast(int a) { return same((int &)static_cast<const int &>(static_cast<int &&>(42))) && *saved == a; }
int named(int a) { return remember(static_cast<Ref>(42)) && *saved == a; }
int lvalue(int a, int b) { return same(a) && b; }
int main() {
  if (!direct(42) || direct(1) || sum(1) != 43 || !pointer(remember, 42) || pointer(remember, 1)) return 1;
  if (!indexed(42) || indexed(1)) return 3;
  if (!method(Keeper{}, 42) || method(Keeper{}, 1) || !cast(42) || cast(1) || !named(42) || named(1)) return 2;
  return !lvalue(1, 2) || lvalue(0, 1) || lvalue(1, 0);
}
"""})
    rep, err = rebuilt_like_probed(proj, "f.c", "$CXX -std=c++17 -O1 -x c++ f.c -o t")
    for fn in ("direct", "sum", "pointer", "indexed", "method", "cast", "named"):
        made = [m for m in by_fn(rep, fn) if m["rule"] in ("logical-op", "logical-operand", "arithmetic-op")]
        assert made and not [m for m in made if m["probe_eligible"]], (fn, made)
    assert "temporary-lifetime" in err, err
    assert by_fn(rep, "lvalue") and all(m["probe_eligible"] for m in by_fn(rep, "lvalue")), by_fn(rep, "lvalue")


def exhausted_margins():
    """Without a slot left the margins of a comparison are judged by rebuilding as the others are, or say why not."""
    wide = " + ".join(["b"] * 80)
    proj = project("exhausted", {"f.c": f"int least(int a, int b) {{ return a < b ? a : b; }}\nint wide(int a, int b) {{ return a < {wide}; }}\n",
                                 "t.c": "int least(int, int); int wide(int, int);\n"
                                        "int main(void) { return least(1, 2) != 1 || least(2, 1) != 1 || wide(79, 1) != 1 || wide(80, 1) != 0; }\n"})
    margins = lambda rep, fn: {m["id"]: m for m in by_fn(rep, fn) if m["rule"] == "comparison-margin"}
    build = "$CC -std=c11 f.c t.c -o t"
    # the wrapper alone: a mutant's own build has no work directory
    full = "{ [ -z \"$TMT_WORK_DIR\" ] || echo 98304 > \"$TMT_WORK_DIR/site_counter.dat\"; } && " + build
    probe, _ = analyze(proj, build=build)
    source, err = analyze(proj, build=full)
    assert "probe-slots" in err and not [m for m in source["findings"] if m["probe_eligible"]], (err, source["findings"])
    for fn in ("least", "wide"):
        assert len(margins(probe, fn)) == 2 and margins(probe, fn).keys() == margins(source, fn).keys(), (fn, by_fn(source, fn))
    for k, m in margins(source, "least").items():
        assert judged(m) == judged(margins(probe, "least")[k]) and m["evidence"] == "source-replay", m
    # too long for the form a margin is rebuilt in
    assert all(m["verdict"] == "non-viable" and "margin" in m["detail"] for m in margins(source, "wide").values()), margins(source, "wide")
    r = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--build-cmd", full, "--test-files", "t.c",
                        "--test-file-cmd", "./t {}", "f.c"], capture_output=True, text=True, timeout=600)
    left = margins(json.loads(r.stdout), "least").values()
    assert len(left) == 2 and all(m["verdict"] == "non-viable" and "probe-slots" in m["detail"] for m in left), (left, r.stderr[-1500:])


def refused_probe():
    """A compiler that takes no statement expression: these mutants are judged by rebuilding, and the run says why."""
    refused_once("refused", "TMT_RT_AUTO", True)


def refused_logic():
    """The same for && and ||, whose probes go after those of the switched operators."""
    refused_once("refused-logic", "tmt_rt_gate_logic_mode(.*[?{]", False)


def refused_once(name, pattern, logic_probed):
    proj = project(name, {"f.c": "int f(int a, int b) { return a + b; }\nint g(int a) { return a > 3; }\nint h(int a, int b) { return a && b; }\n",
                          "t.c": """int f(int, int); int g(int); int h(int, int);
int main(void) { return f(2, 3) != 5 || g(4) != 1 || g(3) != 0 || !h(1, 1) || h(0, 1) || h(1, 0); }
"""})
    wrapper = os.path.join(proj, "cc.sh")
    with open(wrapper, "w") as f:
        f.write("#!/bin/sh\nfor a in \"$@\"; do case \"$a\" in *inst/tu_*) "
                f"grep -q '{pattern}' \"$a\" 2>/dev/null && {{ echo 'no statement expressions' >&2; exit 1; }} ;; esac; done\n"
                "exec cc \"$@\"\n")
    os.chmod(wrapper, 0o755)
    env = dict(os.environ, TMT_REAL_CC=wrapper)
    r = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--build-cmd", "$CC f.c t.c -o t",
                        "--test-cmd", "./t", "f.c"], capture_output=True, text=True, timeout=600, env=env)
    rep = json.loads(r.stdout)
    assert r.returncode == 0 and rep["evaluation"] == "complete", (r.returncode, r.stdout[-1500:], r.stderr[-1500:])
    assert f"probe-not-compiled {1 if logic_probed else 4}" in r.stderr, r.stderr
    f, g, h = by_fn(rep, "f"), by_fn(rep, "g"), by_fn(rep, "h")
    assert [(m["probe_eligible"], m["verdict"]) for m in h] == [(logic_probed, "killed")] * 3, h
    assert [(m["probe_eligible"], m["verdict"]) for m in f] == [(False, "killed")], f
    assert g and all(m["probe_eligible"] and m["verdict"] == "killed" for m in g), g


def files_only():
    """--test-file-cmd alone cannot rebuild: the added rules leave out what they cannot switch, and do not end the run."""
    proj = project("files-only", {"h.h": "static inline int plus(int a, int b) { return a && b ? a + b : b; }\n",
                                  "f.c": """#include "h.h"
double fused(double a, double b, double c) { return a * b + c; }
int f(int a) { return a > 3 ? plus(a, 1) : 0; }
int sum(int a, int b) { return a + b; }
""", "t.c": """double fused(double, double, double); int f(int); int sum(int, int);
int main(void) { return fused(2, 3, 4) != 10 || f(4) != 5 || f(3) != 0 || sum(2, 3) != 5; }
"""})
    r = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "json", "--build-cmd", "$CC f.c t.c -o t",
                        "--test-files", "t.c", "--test-file-cmd", "./t {}", "f.c", "h.h"], capture_output=True, text=True, timeout=600)
    rep = json.loads(r.stdout)
    assert r.returncode in (0, 2) and rep["evaluation"] == "complete", (r.returncode, r.stdout[-1500:], r.stderr[-1500:])
    assert "need --test-cmd to be judged by a rebuild (left out of the score): " in r.stderr, r.stderr
    assert "floating-point 2" in r.stderr and "no-probe 4" in r.stderr, r.stderr
    left = [m for m in rep["findings"] if m["fn"] in ("fused", "plus")]
    assert len(left) == 6 and all(m["verdict"] == "non-viable" and "--test-cmd" in m["detail"] for m in left), left
    assert [m["verdict"] for m in by_fn(rep, "sum")] == ["killed"], by_fn(rep, "sum")


if len(sys.argv) > 4:  # names of single cases to run alone
    for only in sys.argv[4:]:
        globals()[only]()
        print(f"[cli] {only} ok")
    sys.exit(0)
with open(pict_tsv, newline="") as fh:
    rows = list(csv.DictReader(fh, delimiter="\t"))
assert len(rows) >= 80, len(rows)
groups = {}
for n, r in enumerate(rows):
    groups.setdefault((r["Profile"], r["Compiler"]), []).append((n, r))
with concurrent.futures.ThreadPoolExecutor(max_workers=int(os.environ.get("BROAD_JOBS", "3"))) as pool:
    matrix = [pool.submit(check_group, k, v) for k, v in groups.items()]
    singles = [pool.submit(fn) for fn in (parity, short_circuit, constants, unreached_and_unchanged, comparisons_only, cxx, cxx_operators, cxx_types,
                                               lifetimes, floating, chains, dead_branches, constant_functions, wanted_rules, selected_note,
                                               parallel_slots, own_names, hidden_names, constant_conditions, init_statements, constant_p, identities,
                                               hidden_constexpr, constant_margins, gnu_margins, dropped_operand,
                                               wrapping, rvalue_references, exhausted_margins, refused_probe, refused_logic, files_only)]
    errors = [e for e in (job.exception() for job in matrix + singles) if e is not None]
for e in errors[1:]:
    print(f"[cli] also failed: {type(e).__name__}: {str(e)[:1200]}", file=sys.stderr)
if errors:
    raise errors[0]
assert sum(job.result() for job in matrix) == len(rows)
print(f"[cli] S45 broad targeted profile: {len(rows)} PICT rows in {len(groups)} runs, parity with rebuilding, "
      "short circuit, constants, dead branches, unreached, floating point, lifetimes, C++, refused probes, wanted rules, slots.")
