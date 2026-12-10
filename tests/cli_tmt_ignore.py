#!/usr/bin/env python3
"""PICT matrix for tmt:ignore directives (verification/pict/tmt_ignore.tsv).

A directive hides mutants of every expression on its line (an expression over several lines is on
each of them) and, from a line holding only the comment, of the expressions on the next line. With
no bracket (or "*") it hides every such mutant, with "[rule,...]" only mutants of those rules,
"rule@col" / "*@col" only those at that 1-based column, and "rule:replacement" only the mutant
with that replacement text. Rule names match whole. The test computes the expected ignored set from
the directive and compares it with the report, mutant by mutant.

The code is `return a < 5 && b <= 7;`: `a < 5` and the `&&` expression start at column 10, and
`b <= 7` at column 19 (column 10 on its own line when the expression is split).

Columns:
  Form       bare, rule (comparison-boundary), rule_col (comparison-boundary@<b>),
             rule_col_miss (comparison-boundary@<b - 1>), star_col (*@<b>),
             multi (integer-threshold@<b>, logical-operand), superstring (logical-operand, which
             contains the name logical-op), replacement (integer-threshold:b <= 8, one of b's two
             threshold mutants)
  Placement  same_line (after the code), previous_line (a comment line above it, indented with a
             tab and blanks), previous_code_line (after `z*=1;` on the line above: must not
             apply, though its second character is the '*' of a comment), next_line (a comment
             line below: must not apply), split_expression (the expression over two lines, the
             directive after the second)
  Comment    line (//) or block (/* */)
  Path       list (libclang scan only) or analyze (built through tmt-cc and run)

Usage: cli_tmt_ignore.py <tmtc> <scratch dir> <pict tsv>
"""
import csv
import json
import os
import subprocess
import sys

tmtc, scratch, pict_tsv = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]


def directive(form, b_col):
    return {
        "bare": "tmt:ignore equivalent",
        "rule": "tmt:ignore[comparison-boundary] equivalent",
        "rule_col": f"tmt:ignore[comparison-boundary@{b_col}] equivalent",
        "rule_col_miss": f"tmt:ignore[comparison-boundary@{b_col - 1}] equivalent",
        "star_col": f"tmt:ignore[*@{b_col}] equivalent",
        "multi": f"tmt:ignore[integer-threshold@{b_col}, logical-operand] equivalent",
        "superstring": "tmt:ignore[logical-operand] equivalent",
        "replacement": "tmt:ignore[integer-threshold:b <= 8] equivalent",
    }[form]


def covers(form, b_col, fd):
    rule, col, repl = fd["rule"], fd["col"], "".join(fd["replacement"].split())
    return {
        "bare": True,
        "rule": rule == "comparison-boundary",
        "rule_col": rule == "comparison-boundary" and col == b_col,
        "rule_col_miss": False,
        "star_col": col == b_col,
        "multi": (rule == "integer-threshold" and col == b_col) or rule == "logical-operand",
        "superstring": rule == "logical-operand",
        "replacement": rule == "integer-threshold" and repl == "b<=8",
    }[form]


TEST = r'''int f(int a, int b);
int main(void) {
  static const int as[] = { 3, 4, 5, 6 }, bs[] = { 6, 7, 8, 9 };
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++)
      if (f(as[i], bs[j]) != (as[i] < 5 && bs[j] <= 7)) return 1;
  return 0;
}
'''

with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert rows, "empty PICT table"

for idx, row in enumerate(rows):
    form, place, comment, path = row["Form"], row["Placement"], row["Comment"], row["Path"]
    proj = os.path.join(scratch, f"row{idx}")
    os.makedirs(proj)
    split = place == "split_expression"
    b_col = 10 if split else 19
    d = directive(form, b_col)
    text = f"// {d}" if comment == "line" else f"/* {d} */"
    if place == "same_line":
        body = f"  return a < 5 && b <= 7; {text}\n"
    elif place == "previous_line":
        body = f"\t  {text}\n  return a < 5 && b <= 7;\n"
    elif place == "previous_code_line":
        body = f"  int z = a;\n  z*=1; {text}\n  return z < 5 && b <= 7;\n"
    elif place == "next_line":
        body = f"  return a < 5 && b <= 7;\n  {text}\n"
    else:
        body = f"  return a < 5 &&\n         b <= 7; {text}\n"
    with open(os.path.join(proj, "f.c"), "w") as f:
        f.write("int f(int a, int b) {\n" + body + "}\n")
    with open(os.path.join(proj, "t.c"), "w") as f:
        f.write(TEST)
    code_line = {"same_line": 2, "split_expression": 2, "next_line": 2, "previous_line": 3}.get(place, 4)

    args = [tmtc, path, "--dir", proj, "--no-config", "--full", "--format", "json", "--quiet"]
    if path == "analyze":
        args += ["--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app"]
    args.append("f.c")
    res = subprocess.run(args, capture_output=True, text=True, timeout=300)
    ctx = f"row {idx} {row}: rc={res.returncode} stderr={res.stderr[-1200:]} stdout={res.stdout[:1500]}"
    rep = json.loads(res.stdout) if res.stdout.strip() else {}
    found = rep.get("findings", [])

    def fixture_stmt(fd):
        # z*=1 (previous_code_line) is there to carry the directive: its compound-assign and
        # statement-remove mutants are equivalent, and survive unless the directive names them
        return place == "previous_code_line" and fd["line"] == 3

    if place == "previous_code_line":
        # exactly its two mutants, judged (equivalent: they survive, or are ignored when named)
        mine = sorted((fd["rule"], fd["replacement"]) for fd in found if fixture_stmt(fd))
        assert mine == [("compound-assign", "z/=1"), ("statement-remove", "(void)0")], f"{ctx} {mine}"
        # equivalent: survived (z is z either way), or ignored when the directive names them
        assert all(fd["verdict"] not in ("non-viable", "error", "incomplete", "timeout", "killed", "unreached")
                   for fd in found if fixture_stmt(fd)), (ctx, [(fd["rule"], fd["verdict"]) for fd in found if fixture_stmt(fd)])
    survivors_elsewhere = [fd for fd in found if fd["verdict"] not in ("killed", "ignored") and not fixture_stmt(fd)]
    assert res.returncode == 0 or (res.returncode == 2 and path == "analyze" and not survivors_elsewhere), ctx
    rules = {(fd["rule"], fd["col"]) for fd in found}
    # Every kind of mutant the directives name is there, at both columns
    for need in (("comparison-boundary", 10), ("comparison-boundary", b_col), ("integer-threshold", b_col),
                 ("logical-op", 10), ("logical-operand", 10)):
        assert need in rules, f"{ctx} missing {need}"

    def on_directive_line(fd):
        if place == "next_line":
            return False
        if place == "previous_code_line":
            # not the return below it; the statement z*=1 it follows is on its line (--full makes
            # compound-assign and statement-remove mutants there)
            return fd["line"] == 3
        if split:
            # The && expression, and the returned value, start on line 2 and end on line 3, where
            # the directive is
            return fd["rule"].startswith("logical") or fd["rule"] == "return-value" or fd["line"] == 3
        return fd["line"] == code_line

    expected_ignored = 0
    for fd in found:
        want = on_directive_line(fd) and covers(form, b_col, fd)
        expected_ignored += want
        got = fd["verdict"] == "ignored"
        assert got == want, f"{ctx} {fd['rule']}@{fd['line']}:{fd['col']} ({fd['replacement']}): ignored={got} want={want}"
        if want:
            assert (fd.get("detail") or "") == "equivalent", f"{ctx} detail {fd.get('detail')!r}"
        elif path == "analyze" and not fixture_stmt(fd):
            assert fd["verdict"] == "killed", f"{ctx} {fd['rule']}@{fd['col']} verdict {fd['verdict']}"
    if path == "analyze":
        assert rep["summary"]["ignored"] == expected_ignored, ctx

# Only comments hold directives, and only the first tag of a comment counts; a line that starts
# with a comment but holds code is no comment line
CASES = [
    # (body, {(rule, line): reason} expected ignored; anything else must not be)
    ("  return a < 5 && b <= 7; // tmt:ignore[comparison-boundary] tracked under tmt:ignore policy\n",
     {("comparison-boundary", 2): "tracked under tmt:ignore policy"}),
    ("  /* lead */ int z = a; // tmt:ignore whole line\n  return z < 5 && b <= 7;\n", {}),
    ("  const char *s = \"// tmt:ignore\"; (void)s;\n  return a < 5 && b <= 7;\n", {}),
    ("  return a < 5 && b <= 7; /* tmt:ignore[logical-op] r */ /* tmt:ignore[logical-operand] q */\n",
     {("logical-op", 2): "r", ("logical-operand", 2): "q"}),
    ("  return a < 5 /* tmt:ignore[comparison-negation] r */ && b <= 7;\n", {("comparison-negation", 2): "r"}),
    # A block comment over two lines: one directive (the second tag is in its reason) on both lines
    ("  return a < 5 /* tmt:ignore[comparison-boundary] r\n   tmt:ignore in the reason */ && b <= 7;\n",
     {("comparison-boundary", 2): None, ("comparison-boundary", 3): None}),
    # The tag on the closing line of a block comment that code follows
    ("  /* note\n  tmt:ignore[comparison-negation] r */ return a < 5 && b <= 7;\n",
     {("comparison-negation", 3): "r"}),
    # A multi-line comment directly above the code
    ("  /* tmt:ignore[comparison-boundary] r\n     more */\n  return a < 5 && b <= 7;\n",
     {("comparison-boundary", 4): None}),
    # A string continued onto the next line holds no comment
    ("  const char *s = \"x\\\n// tmt:ignore\"; (void)s;\n  return a < 5 && b <= 7;\n", {}),
    # A digit separator is no character literal (C23)
    ("  return a < 1'000 && b <= 7; // tmt:ignore equivalent\n",
     {(r, 2): "equivalent" for r in ("comparison-boundary", "comparison-negation", "integer-threshold",
                                     "logical-op", "logical-operand", "return-value")}),
]
for ci, (body, want) in enumerate(CASES):
    proj = os.path.join(scratch, f"case{ci}")
    os.makedirs(proj)
    with open(os.path.join(proj, "f.c"), "w") as f:
        f.write("int f(int a, int b) {\n" + body + "}\n")
    res = subprocess.run([tmtc, "list", "--dir", proj, "--no-config", "--full", "--format", "json",
                          "--parse-arg", "-std=c2x", "f.c"], capture_output=True, text=True, timeout=300)
    assert res.returncode == 0, f"case {ci}: {res.stdout[:800]} {res.stderr[-800:]}"
    found = json.loads(res.stdout)["findings"]
    assert found, f"case {ci}: no findings"
    for fd in found:
        key = (fd["rule"], fd["line"])
        got = fd["verdict"] == "ignored"
        assert got == (key in want), f"case {ci} {body!r}: {fd['rule']}@{fd['line']}:{fd['col']} ignored={got}"
        if got and want[key] is not None:
            assert fd.get("detail") == want[key], f"case {ci}: detail {fd.get('detail')!r} want {want[key]!r}"

# A survivor of a rule the directive does not name stays reported, marked as not covered, with
# the entries that would cover it
proj = os.path.join(scratch, "unmatched")
os.makedirs(proj)
with open(os.path.join(proj, "f.c"), "w") as f:
    f.write("int f(int prec) {\n  return prec <= 17; // tmt:ignore[comparison-boundary] checked by the caller\n}\n")
with open(os.path.join(proj, "t.c"), "w") as f:
    f.write("int f(int);\nint main(void) { return f(0) == 1 && f(40) == 0 ? 0 : 1; }\n")
reports = {}
for fmt in ("json", "text", "markdown"):
    res = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", fmt, "--quiet",
                          "--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app", "f.c"],
                         capture_output=True, text=True, timeout=600)
    assert res.returncode == 2, f"unmatched {fmt}: rc={res.returncode} {res.stdout[-1500:]} {res.stderr[-800:]}"
    reports[fmt] = res.stdout
found = json.loads(reports["json"])["findings"]
by_rule = {}
for fd in found:
    by_rule.setdefault(fd["rule"], []).append(fd)
assert all(fd["verdict"] == "ignored" and not fd.get("ignore_unmatched") for fd in by_rule["comparison-boundary"]), found
thr = [fd for fd in by_rule["integer-threshold"] if fd["verdict"] not in ("killed", "ignored")]
assert thr and all(fd.get("ignore_unmatched") for fd in thr), found
assert "the tmt:ignore here does not cover this mutant; it would need tmt:ignore[integer-threshold], " \
       "[integer-threshold@" in reports["text"] and "[integer-threshold:prec <= 1" in reports["text"], reports["text"]
assert "(not covered by the tmt:ignore here)" in reports["markdown"], reports["markdown"]
# Only survivors are marked: not a killed mutant beside them, nor a candidate list never run
killed = [fd for fd in found if fd["verdict"] == "killed"]
assert killed and not any(fd.get("ignore_unmatched") for fd in killed), found
res = subprocess.run([tmtc, "list", "--dir", proj, "--no-config", "--format", "json", "f.c"],
                     capture_output=True, text=True, timeout=600)
assert res.returncode == 0 and not any(fd.get("ignore_unmatched") for fd in json.loads(res.stdout)["findings"]), res.stdout[:800]
# A replacement that holds "]" cannot be named in a directive: only the rule and column are suggested
with open(os.path.join(proj, "f.c"), "w") as f:
    f.write("int f(const int *a) {\n  return a[0] <= 17; // tmt:ignore[comparison-boundary] checked by the caller\n}\n")
with open(os.path.join(proj, "t.c"), "w") as f:
    f.write("int f(const int *);\nint main(void) { int x = 0, y = 40; return f(&x) == 1 && f(&y) == 0 ? 0 : 1; }\n")
res = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--format", "text", "--quiet",
                      "--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app", "f.c"],
                     capture_output=True, text=True, timeout=600)
assert "it would need tmt:ignore[integer-threshold] or [integer-threshold@" in res.stdout and \
    "[integer-threshold:a[0]" not in res.stdout, res.stdout[-1500:]
print(f"[cli] S21 tmt:ignore PICT matrix: {len(rows)}/{len(rows)} rows and {len(CASES)} comment cases verified.")
print("[cli] S21 a survivor the tmt:ignore on its line does not name is marked, with the entries that would.")
