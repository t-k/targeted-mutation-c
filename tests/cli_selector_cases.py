"""An exact replacement inside a list and a source replay with strict warnings."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

tmtc = Path(sys.argv.pop(1)).resolve()


def run_case(body, test, path, rule, *options, flags=""):
    with tempfile.TemporaryDirectory() as root:
        Path(root, "f.c").write_text(body)
        Path(root, "t.c").write_text(test)
        args = [str(tmtc), path, "--dir", root, "--no-config", "--format", "json", "--rule", rule, *options]
        if path == "analyze":
            args.extend(["--build-cmd", f"$CC -std=c11 {flags} f.c t.c -o app", "--test-cmd", "./app"])
        result = subprocess.run([*args, "f.c"], text=True, capture_output=True, timeout=120)
        assert result.returncode in (0, 2), (result.returncode, result.stderr[-900:], result.stdout[:800])
        return json.loads(result.stdout)["findings"]


class Selector(unittest.TestCase):
    def test_exact(self):
        with (Path(__file__).resolve().parents[1] / "verification/pict/selector.tsv").open() as f:
            rows = list(csv.DictReader(f, delimiter="\t"))
        self.assertTrue(rows)
        prefix = "  return i < n && "
        for row in rows:
            with self.subTest(row=row):
                col = f"@{len(prefix) + 1}" if row["Column"] == "explicit" else ""
                limit = "1" if row["Match"] == "miss" else "0"
                spec = rf"comparison-boundary{col}:cmp(a[i\]\, k) <= {limit}"
                if row["List"] == "multiple":
                    spec = "comparison-boundary@1, " + spec + ", *@1"
                spec += r"\]" if row["Match"] == "unterminated" else "]"
                body = ("int cmp(int, int);\nint f(int *a, int i, int n, int k) {\n"
                        f"{prefix}cmp(a[i], k) < 0; // tmt:ignore[{spec} equivalent\n}}\n")
                test = """int cmp(int x, int y) { return x - y; }
int f(int *, int, int, int);
int main(void) { int a[] = {1, 0}; return f(a, 0, 1, 1) || f(a, 1, 1, 1); }
"""
                found = run_case(body, test, row["Path"], "comparison-boundary")
                by_expr = {m["replacement"]: m for m in found}
                self.assertEqual(set(by_expr), {"i <= n", "cmp(a[i], k) <= 0"})
                for expr, m in by_expr.items():
                    ignored = row["Match"] == "exact" and expr.startswith("cmp")
                    self.assertEqual(m["verdict"] == "ignored", ignored, m)
                    if ignored:
                        self.assertEqual(m["detail"], "equivalent")
                    elif row["Path"] == "analyze":
                        self.assertEqual(m["verdict"], "killed", m)

    def test_literal(self):
        for literal, selector in [(r"'\\'", r"'\\\\'"), (r"'\n'", r"'\n'")]:
            body = (f"int f(int k) {{ return k < {literal}; }} "
                    f"// tmt:ignore[comparison-boundary:k <= {selector}] exact\n")
            found = run_case(body, "", "list", "comparison-boundary")
            self.assertEqual([m["verdict"] for m in found], ["ignored"], found)

    def test_or_chain(self):
        body = "int f(int a, int b, int c) { return a || b || c; }\n"
        test = "int f(int, int, int); int main(void) { return !f(0, 1, 0); }\n"
        found = run_case(body, test, "analyze", "logical-op", "--source-only", flags="-Wall -Werror -Wparentheses")
        self.assertEqual({"((a) && (b))", "((a || b) && (c))"}, {m["replacement"] for m in found})
        for m in found:
            self.assertEqual((m["verdict"], m["evidence"]), ("killed", "source-replay"), m)

    def test_chain(self):
        body = "int f(int a, int b, long long c) { return a && b && c == 0LL; }\n"
        test = """int f(int, int, long long);
int main(void) { return f(1, 0, 0) || f(1, 1, 1); }
"""
        found = run_case(body, test, "analyze", "logical-op", "--source-only", flags="-Wall -Werror -Wparentheses")
        self.assertEqual(len(found), 2, found)
        self.assertEqual({"(a || b)", "((a && b) || (c == 0LL))"}, {m["replacement"] for m in found})
        for m in found:
            self.assertEqual((m["verdict"], m["evidence"]), ("killed", "source-replay"), m)


if __name__ == "__main__":
    unittest.main()
