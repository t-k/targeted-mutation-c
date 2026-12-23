"""Check what the scan takes and leaves out, and how the mutants of long and multi-line expressions are written."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

tmtc = str(Path(sys.argv[1]).absolute())
# The compiler tmt-cc runs is the one the fixtures are tried with
CC = os.environ.get("TMT_REAL_CC") or os.environ.get("CC") or "cc"
ENV = {**os.environ, "TMT_REAL_CC": CC}


def run(root, mode, *opts, build="", test="./app"):
    cmd = [tmtc, mode, "--dir", str(root), "--no-config", "--format", "json", *opts]
    if mode == "analyze":
        # A generous limit: a mutant here never hangs, and a busy machine must not make it look so
        cmd += ["--build-cmd", build, "--test-cmd", test, "--timeout", "60"]
    proc = subprocess.run(cmd, text=True, capture_output=True, timeout=600, env=ENV)
    assert proc.stdout.startswith("{"), (cmd, proc)
    report = json.loads(proc.stdout)
    assert report["evaluation"] == "complete", (cmd, proc.stderr, report)
    return report, proc


def found(report, rule=None):
    return [m for m in report["findings"] if rule is None or m["rule"] == rule]


def compiles(root, *args):
    """Whether the plain compiler takes the fixture (a language version or a flag it may not know)"""
    out = root / "plain"
    ok = subprocess.run([CC, *args, "-o", str(out)], cwd=root, capture_output=True, timeout=120).returncode == 0
    if ok:
        assert subprocess.run([str(out)], cwd=root, timeout=60).returncode == 0, args
        out.unlink()
    return ok


def judged(report):
    s = report["summary"]
    assert s["mutants_total"] > 0 and s["non_viable"] == 0 and s["incomplete"] == 0, report
    return {(m["line"], m["rule"], m["replacement"]): m["verdict"] for m in report["findings"]}


def openmp(root):
    """Regions libclang hides are named: never "parsed cleanly" alone"""
    (root / "a.c").write_text(
        "int count(const int *v, int n, int lim) {\n  int c = 0;\n#pragma omp parallel for reduction(+ : c)\n"
        "  for (int i = 0; i < n; i++) {\n    if (v[i] > lim) c++;\n  }\n  return c;\n}\n"
        "int main(void) { int v[3] = {1, 2, 3}; return count(v, 3, 2) != 1; }\n")
    hidden = ["--parse-arg", "-fopenmp", "--lines", "a.c:1-8", "a.c"]
    report, proc = run(root, "list", *hidden)
    assert found(report) == [] and report["scan"]["parse_errors"] == 0, report
    assert report["scan"]["openmp_regions_not_scanned"] == 1, report["scan"]
    assert "warning: OpenMP: 1 region(s) not scanned in 1 file(s) (first: a.c:4)" in proc.stderr, proc.stderr
    text = subprocess.run([tmtc, "list", "--dir", str(root), "--no-config", "--format", "text", *hidden],
                          text=True, capture_output=True, timeout=60)
    assert "OpenMP regions were not scanned" in text.stdout and "parsed cleanly" not in text.stdout, text

    # Out of --lines, no region was left out; without the flag there is none
    for opts in (["--parse-arg", "-fopenmp", "--lines", "a.c:9"], []):
        report, proc = run(root, "list", *opts, "a.c")
        assert "openmp_regions_not_scanned" not in report["scan"] and "OpenMP" not in proc.stderr, (opts, proc)

    if not compiles(root, "-std=c11", "-fopenmp", "a.c"):
        return "OpenMP build not checked: the compiler has none"
    build = "$CC -std=c11 -fopenmp a.c -o app"
    report, proc = run(root, "analyze", "--lines", "a.c:1-8", "a.c", build=build)
    assert report["scan"]["openmp_regions_not_scanned"] == 1 and "1 region(s) not scanned" in proc.stderr, (report, proc)
    # What the warning advises works
    report, proc = run(root, "analyze", "--source-only", "--parse-arg", "-fno-openmp", "--lines", "a.c:5", "a.c", build=build)
    assert judged(report)[(5, "comparison-boundary", "v[i] >= lim")] == "killed", report
    assert "OpenMP" not in proc.stderr, proc.stderr


def long_operand(root):
    """Operands past the 255 bytes of a record: each mutant has its own id and writes its own text"""
    field = "front_left_wheel_speed_in_millimetres_per_second_as_measured_by_the_sensor"
    sums = " +\n         ".join(f"r->{field}" for _ in range(4))
    (root / "a.c").write_text(
        f"struct reading {{ int {field}; }};\n"
        f"int fast(const struct reading *r) {{\n  return {sums} > 100;\n}}\n"
        f"int both(const struct reading *r, int on) {{\n  if ({sums} > 100 && on)\n    return 7;\n  return 0;\n}}\n"
        "int main(void) {\n  struct reading a = {25}, b = {26}, c = {24};\n"
        "  return fast(&a) || !fast(&b) || fast(&c) || both(&a, 1) || both(&b, 1) != 7 || both(&b, 0);\n}\n")
    build = "$CC -std=c11 -Wall -Werror a.c -o app"
    scope = ["--full", "--exclude-rule", "arithmetic-op", "--lines", "a.c:2-15", "a.c"]
    ids, seen = set(), {}
    for mode in ([], ["--source-only"]):
        report, _ = run(root, "analyze", *mode, *scope, build=build)
        verdicts = judged(report)
        ids = {m["id"] for m in report["findings"]}
        assert len(ids) == len(report["findings"]), report["findings"]
        thresholds = {m["param_u64"]: m["verdict"] for m in found(report, "integer-threshold") if m["line"] == 3}
        # 100 and 104 are tested, no sum of four between them: > 99 is killed, > 101 is not
        assert set(thresholds) == {99, 101}, report["findings"]
        assert thresholds[99] == "killed" and thresholds[101] != "killed", thresholds
        assert {m["replacement"] for m in found(report, "condition-const")} >= {"1", "0"}, verdicts
        whole = found(report, "condition-negate") + found(report, "logical-operand")
        assert len(whole) >= 3 and all(m["verdict"] == "killed" for m in whole), whole
        for m in report["findings"]:
            assert seen.setdefault((m["line"], m["rule"], m["replacement"]), m["id"]) == m["id"], m
    listed, _ = run(root, "list", "--source-only", *scope)
    assert {m["id"] for m in listed["findings"]} == ids, "list and analyze name the mutants alike"


def macro_edges(root):
    """An expression a macro cuts is left out and counted; one it writes whole stays"""
    (root / "a.c").write_text(
        "#include <stddef.h>\n#include <stdatomic.h>\n#include <stdbool.h>\n"
        "#define LIMIT 8\n#define SMALL_OR_FORCED limit || forced\n#define WITH_BONUS(x) + x\n#define ID(x) x\n"
        "#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))\nstatic int k[3];\n"
        "int cut1(int size, int limit, int forced) { return size <= SMALL_OR_FORCED; }\n"
        "int cut2(int a, int b) { return a < 1 WITH_BONUS(b); }\n"
        "int cut3(int a, int b) { return a < 1 + ID(b); }\n"
        "int whole1(int a) { return a < LIMIT; }\n"
        "int whole2(size_t i) { return i < COUNT_OF(k); }\n"
        "int whole3(const int *p) { return p != NULL; }\n"
        "int whole4(int a) { static atomic_bool w; return a && !atomic_exchange(&w, true); }\n")
    report, _ = run(root, "list", "--source-only", "--exclude-rule", "macro-swap", "a.c")
    lines = {m["line"] for m in report["findings"]}
    assert lines == {13, 14, 15, 16}, report["findings"]
    assert report["scan"]["macro_generated"] >= 3, report["scan"]


def cxx_names(root):
    """Methods of one name in two classes, overloads, constructors, destructors, conversions, templates"""
    (root / "a.hpp").write_text(
        "namespace net {\n"
        "struct Upload { int n; bool fits(int max) const { return n < max; } };\n"
        "struct Batch { int n; bool fits(int max) const { return n < max; } };\n"
        "}\n"
        "struct Gauge {\n  int v;\n"
        "  Gauge(int a) : v(0) { if (a > 3) v = a; }\n"
        "  ~Gauge() { if (v > 90) v = 0; }\n"
        "  operator bool() const { return v > 5; }\n};\n"
        "template <typename T> bool above(T a, T b) { int n = 3; return n > 2 && a > b; }\n"
        "inline bool same(int a, int b) { return a == b; }\n"
        "inline bool same(long a, long b) { return a == b; }\n")
    (root / "a.cpp").write_text(
        "#include \"a.hpp\"\nint main() {\n  net::Upload u{1}; net::Batch b{2};\n"
        "  if (!u.fits(2) || u.fits(1) || !b.fits(3)) return 1;\n"
        "  Gauge g(4), h(6);\n  if (g || !h || !above(2, 1)) return 1;\n"
        "  return !same(1, 1) || !same(2L, 2L) || same(1L, 2L);\n}\n")
    scope = ["--source-only", "--rule", "comparison-boundary", "--rule", "comparison-negation",
             "--parse-arg=-xc++", "--parse-arg=-std=c++17", "a.hpp"]
    listed, _ = run(root, "list", *scope)
    names = {(m["line"], m["fn"]) for m in listed["findings"]}
    assert names == {(2, "net::Upload::fits"), (3, "net::Batch::fits"), (7, "Gauge::Gauge"), (8, "Gauge::~Gauge"),
                     (9, "Gauge::operator bool"), (11, "above"), (12, "same"), (13, "same")}, names
    ids = {m["id"] for m in listed["findings"]}
    assert len(ids) == len(listed["findings"]), listed["findings"]
    report, _ = run(root, "analyze", "--include-headers", *scope, build="$CXX -std=c++17 a.cpp -o app")
    assert {m["id"] for m in report["findings"]} == ids, (ids, report["findings"])
    verdicts = judged(report)
    assert verdicts[(2, "comparison-boundary", "n <= max")] == "killed", verdicts
    assert verdicts[(3, "comparison-boundary", "n <= max")] != "killed", verdicts


def strict_flags(root):
    """The probes compile under the warnings a project turns into errors, and in C89"""
    (root / "a.c").write_text(
        "typedef int (*handler)(int);\n"
        "static int twice(int a) { return a * 2; }\n"
        "static int near_zero(double a) { return a == 0.0; }\n"
        "static int same(const volatile char *a, const volatile char *b) { return a == b; }\n"
        "static int is_twice(handler h) { return h == twice; }\n"
        "static int big(long a, unsigned long b) { return a > 5L && b < 9UL; }\n"
        "int main(void) {\n  char c = 0, d = 0;\n"
        "  return !near_zero(0.0) || near_zero(1.0) || !same(&c, &c) || same(&c, &d) || !is_twice(twice) || is_twice(0) ||\n"
        "         !big(6L, 8UL) || big(5L, 8UL) || big(6L, 9UL);\n}\n")
    flags = "-Wall -Wextra -Werror -Wcast-qual -Wpedantic -Wundef -Wshadow"
    checked = 0
    for std in ("-ansi", "-std=c89 -pedantic-errors", "-std=c11", "-std=gnu17"):
        if not compiles(root, *std.split(), *flags.split(), "a.c"):
            continue
        checked += 1
        # -Wfloat-equal would stop the fixture's own a == 0.0; as a probe it is in the header
        report, _ = run(root, "analyze", "--lines", "a.c:3-6", "a.c", build=f"$CC {std} {flags} -Wfloat-equal a.c -o app")
        verdicts = judged(report)
        assert {line for line, _, _ in verdicts} == {3, 4, 5, 6}, (std, verdicts)
        assert all(v == "killed" for (_, rule, _), v in verdicts.items() if rule == "comparison-negation"), (std, verdicts)
    assert checked >= 2, "no language version was checked"


def constants(root):
    """What must stay a constant is judged by rebuilding, and a test of sizeof is left out"""
    (root / "a.c").write_text(
        "extern void missing(void);\n"
        "int pick(int a) { return __builtin_choose_expr(3 > 2, a > 1, a > 7); }\n"
        "int narrow(int a) {\n  if (sizeof(long) < 4) missing();\n  if (sizeof(long) < 4 && a) missing();\n  return a > 1;\n}\n"
        "int main(void) { return pick(1) || !pick(2) || narrow(1) || !narrow(2); }\n")
    report, _ = run(root, "analyze", "--lines", "a.c:2-7", "a.c", build="$CC -std=gnu11 -O1 a.c -o app")
    judged(report)
    lines = {m["line"] for m in report["findings"]}
    assert lines == {2, 6} and report["scan"]["constant_context"] >= 2, report
    probed = {m["original"]: m["probe_eligible"] for m in report["findings"] if m["line"] == 2}
    assert probed["3 > 2"] is False and probed["a > 1"] is True, report["findings"]

    (root / "a.c").write_text(
        "constexpr int wide = 5 > 3;\n"
        "int f(int a) {\n  constexpr int on = 2 > 1;\n  int box[on + 1];\n  box[0] = a;\n  return box[0] > wide;\n}\n"
        "int main(void) { return f(1) || !f(2); }\n")
    if not compiles(root, "-std=c23", "a.c"):
        return "constexpr not checked: the compiler has none"
    report, _ = run(root, "analyze", "--lines", "a.c:2-7", "a.c", build="$CC -std=c23 a.c -o app")
    judged(report)
    on = [m["probe_eligible"] for m in report["findings"] if m["line"] == 3]
    assert on and not any(on), report["findings"]


def complex_and_bitfields(root):
    """A probe would cast these to a type that loses part of the value: the source is rebuilt"""
    (root / "a.c").write_text(
        "#include <complex.h>\nstruct wide { unsigned long long id : 40; unsigned small : 5; };\n"
        "int is_real_one(double _Complex z) { return z == 1.0; }\n"
        "int below(struct wide w) { return w.id - 1 < 5; }\n"
        "int little(struct wide w) { return w.small < 5; }\n"
        "int main(void) {\n  struct wide w = {0, 5}, x = {3, 4};\n"
        "  /* clang and GCC differ on 0 - 1 in 40 bits; either is what the plain build says */\n"
        "  int wraps = below(w);\n"
        "  return is_real_one(1.0 + 2.0 * I) || !is_real_one(1.0) || !below(x) || wraps != (w.id - 1 < 5) ||\n"
        "         little(w) || !little(x);\n}\n")
    report, _ = run(root, "analyze", "--lines", "a.c:3-5", "a.c", build="$CC -std=c11 a.c -o app")
    judged(report)
    probed = {m["line"]: m["probe_eligible"] for m in report["findings"] if m["rule"] == "comparison-negation"}
    assert probed == {3: False, 4: False, 5: True}, report["findings"]


def byte_order_mark(root):
    source = ("#include <string.h>\nint f(int a) { return a > 3; }\n"
              "int main(void) { return f(3) || !f(4) || strcmp(__FILE__, \"src/a.c\") != 0; }\n")
    (root / "src").mkdir()
    (root / "src/a.c").write_bytes(b"\xef\xbb\xbf" + source.encode())
    for mode in ([], ["--source-only"]):
        report, _ = run(root, "analyze", *mode, "--lines", "src/a.c:2", "src/a.c", build="$CC -std=c11 src/a.c -o app")
        assert judged(report)[(2, "comparison-boundary", "a >= 3")] == "killed", (mode, report)

    # Compiled from its own directory, the file is named as the command names it
    (root / "src/a.c").write_text(source.replace("src/a.c", "a.c"))
    report, _ = run(root, "analyze", "--lines", "src/a.c:2", "src/a.c", build="cd src && $CC -std=c11 a.c -o ../app")
    judged(report)


def changed_lines(root):
    """--lines (and --since, which becomes such ranges) takes an expression any of whose lines it names"""
    lines = ["int ok(int in, int own, int ban) {", "  return in &&", "         own &&", "         !ban;", "}",
             "int main(void) { return !ok(1, 1, 0) || ok(1, 1, 1) || ok(0, 1, 0) || ok(1, 0, 0); }", ""]
    (root / "a.c").write_text("\n".join(lines))
    for line, count in ((2, 2), (3, 2), (4, 1), (5, 0)):
        report, _ = run(root, "list", "--source-only", "--lines", f"a.c:{line}", "a.c")
        assert len(found(report, "logical-op")) == count, (line, report)
        assert count or report["scan"]["out_of_range"] > 0, report


def dropped_sites(root):
    """Conditions past 255 bytes and the statement right after "case K:" are mutated"""
    names = [f"some_quite_long_constant_name_number_{i:02d}" for i in range(8)]
    chain = " ||\n      ".join(f"value == {name}" for name in names)
    source = (
        "enum { " + ", ".join(f"{name} = {i * 3}" for i, name in enumerate(names)) + " };\n"
        f"int known(int value) {{\n  if ({chain}) return 1;\n  return 0;\n}}\n"
        "int step(int kind, int a) {\n  int hit = 0;\n  switch (kind) {\n"
        "  case 1:\n    hit = a > 3;\n    break;\n"
        "  default:\n    hit = a > 5;\n    break;\n  }\n  return hit;\n}\n"
        "int main(void) {\n  return !known(21) || known(22) || step(1, 3) || !step(1, 4) || step(2, 5) || !step(2, 6);\n}\n")
    (root / "a.c").write_text(source)
    text = source.split("\n")
    first, other = (text.index(f"    hit = a > {k};") + 1 for k in (3, 5))
    report, _ = run(root, "analyze", "--source-only", "--full", "--lines", f"a.c:2-{other + 4}", "a.c",
                    build="$CC -std=c11 a.c -o app")
    judged(report)
    assert len(found(report, "condition-const")) == 2 and len(found(report, "condition-negate")) == 1, report["findings"]
    rules = {line: sorted(m["rule"] for m in report["findings"] if m["line"] == line) for line in (first, other)}
    assert rules[first] and rules[first] == rules[other], rules


def split_token(root):
    """The line breaks a shorter replacement keeps go beside its tokens, not into one"""
    (root / "a.c").write_text(
        "static int area(int w, int h1) { return w * h1; }\n"
        "int total(int n1, int w, int h1) {\n  return n1 +\n      area(w, h1);\n}\n"
        "int line(void) { return __LINE__; }\n"
        "int main(void) { return total(1, 2, 3) != 7 || line() != 6; }\n")
    report, _ = run(root, "analyze", "--source-only", "--full", "--rule", "arithmetic-op", "--lines", "a.c:3-4", "a.c",
                    build="$CC -std=c11 a.c -o app")
    assert judged(report)[(3, "arithmetic-op", "(n1)")] == "killed", report


CASES = [openmp, long_operand, macro_edges, cxx_names, strict_flags, constants, complex_and_bitfields, byte_order_mark,
         changed_lines, dropped_sites, split_token]


def check(case):
    with tempfile.TemporaryDirectory() as tmp:
        try:
            return case.__name__, case(Path(tmp).resolve()), None
        except Exception as error:  # reported with the case's name, after the others ran
            return case.__name__, None, error


with ThreadPoolExecutor(max_workers=4) as pool:
    results = list(pool.map(check, CASES))
for name, note, error in results:
    if note:
        print(f"[scan-v024] {name}: {note}")
    if error:
        print(f"[scan-v024] {name} FAILED: {type(error).__name__}: {str(error)[:3000]}", file=sys.stderr)
if any(error for _, _, error in results):
    sys.exit(1)
print(f"[scan-v024] {len(results)} cases verified.")
