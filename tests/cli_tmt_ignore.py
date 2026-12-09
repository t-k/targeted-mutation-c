#!/usr/bin/env python3
"""PICT matrix for tmt:ignore directives (verification/pict/tmt_ignore.tsv).

A directive on a mutant's line or the line before it hides mutants: with no bracket (or "*") every
mutant on the line, with "[rule,...]" only mutants of those rules, and with "rule@col" (or "*@col")
only those at that 1-based column. Rule names match whole. The test computes the expected ignored
set from the directive and compares it with the report, mutant by mutant.

The line under test, `  return a < 5 && b <= 7;`, has sites at column 10 (`a < 5` and the whole
`&&` expression) and column 19 (`b <= 7`).

Columns:
  Form       bare (no bracket), rule (comparison-boundary), rule_col (comparison-boundary@19),
             rule_col_miss (comparison-boundary@18), star_col (*@19),
             multi (integer-threshold@19, logical-operand), superstring (logical-operand, which
             contains the name logical-op)
  Placement  same_line (after the code) or previous_line (a comment line above it)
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

DIRECTIVE = {
    "bare": "tmt:ignore equivalent",
    "rule": "tmt:ignore[comparison-boundary] equivalent",
    "rule_col": "tmt:ignore[comparison-boundary@19] equivalent",
    "rule_col_miss": "tmt:ignore[comparison-boundary@18] equivalent",
    "star_col": "tmt:ignore[*@19] equivalent",
    "multi": "tmt:ignore[integer-threshold@19, logical-operand] equivalent",
    "superstring": "tmt:ignore[logical-operand] equivalent",
}
# (rule, col) -> ignored?  None in a slot means any value
COVERS = {
    "bare": lambda rule, col: True,
    "rule": lambda rule, col: rule == "comparison-boundary",
    "rule_col": lambda rule, col: rule == "comparison-boundary" and col == 19,
    "rule_col_miss": lambda rule, col: False,
    "star_col": lambda rule, col: col == 19,
    "multi": lambda rule, col: (rule == "integer-threshold" and col == 19) or rule == "logical-operand",
    "superstring": lambda rule, col: rule == "logical-operand",
}

CODE = "  return a < 5 && b <= 7;"
TEST = r'''#include <stdio.h>
int f(int a, int b);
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
    d = DIRECTIVE[form]
    text = f"// {d}" if comment == "line" else f"/* {d} */"
    body = f"  {text}\n{CODE}\n" if place == "previous_line" else f"{CODE} {text}\n"
    with open(os.path.join(proj, "f.c"), "w") as f:
        f.write("int f(int a, int b) {\n" + body + "}\n")
    with open(os.path.join(proj, "t.c"), "w") as f:
        f.write(TEST)
    line = 3 if place == "previous_line" else 2

    args = [tmtc, path, "--dir", proj, "--no-config", "--full", "--format", "json", "--quiet"]
    if path == "analyze":
        args += ["--build-cmd", "$CC -std=c11 f.c t.c -o app", "--test-cmd", "./app"]
    args.append("f.c")
    res = subprocess.run(args, capture_output=True, text=True, timeout=300)
    ctx = f"row {idx} {row}: rc={res.returncode} stderr={res.stderr[-1200:]} stdout={res.stdout[:1500]}"
    assert res.returncode == 0, ctx
    rep = json.loads(res.stdout)
    found = [fd for fd in rep["findings"] if fd["line"] == line]
    rules = {(fd["rule"], fd["col"]) for fd in found}
    # The line holds every kind of mutant the directives name, at both columns
    for need in (("comparison-boundary", 10), ("comparison-boundary", 19), ("integer-threshold", 19),
                 ("logical-op", 10), ("logical-operand", 10)):
        assert need in rules, f"{ctx} missing {need}"
    assert len(found) == len(rep["findings"]), ctx
    for fd in found:
        want = COVERS[form](fd["rule"], fd["col"])
        got = fd["verdict"] == "ignored"
        assert got == want, f"{ctx} {fd['rule']}@{fd['col']} ({fd['replacement']}): ignored={got} want={want}"
        if want:
            assert (fd.get("detail") or "").strip() == "equivalent", ctx
        elif path == "analyze":
            assert fd["verdict"] == "killed", f"{ctx} {fd['rule']}@{fd['col']} verdict {fd['verdict']}"
    if path == "analyze":
        assert rep["summary"]["ignored"] == sum(COVERS[form](fd["rule"], fd["col"]) for fd in found), ctx
print(f"[cli] S21 tmt:ignore PICT matrix: {len(rows)}/{len(rows)} rows verified.")
