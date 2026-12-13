"""Check source-only candidates that used to be lost to macro and probe restrictions."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile

tmtc = sys.argv[1]
source = """#include <stdbool.h>
struct state { bool first, second; };
int check(bool a, bool b) { return a && !b; }
int main(void) {
  struct state rec = {false, false};
  rec.first = true;
  rec.second = true;
  if (!check(true, false)) return 1;
  unsigned __int128 elapsed = 1000000000U;
  if (elapsed < 1000000000U) return 1;
  return !(rec.first && rec.second);
}
"""
cases = {
    "call": ("condition-negate", "8", [("false", "true"), ("true", "false")]),
    "field": ("statement-remove", "6-7", [("rec.first = true", "(void)0"), ("rec.second = true", "(void)0")]),
    "wide": ("comparison-boundary", "10", [("elapsed < 1000000000U", "elapsed <= 1000000000U")]),
}


def run(root, mode, *opts):
    cmd = [tmtc, mode, "--dir", str(root), "--no-config", "--format", "json"]
    if mode == "analyze":
        cmd += ["--build-cmd", "$CC -std=c11 a.c -o app", "--test-cmd", "./app"]
    return subprocess.run([*cmd, *opts], text=True, capture_output=True, timeout=120)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "a.c").write_text(source)
    with (Path(__file__).resolve().parents[1] / "verification/pict/scan_cases.tsv").open() as table:
        for row in csv.DictReader(table, delimiter="\t"):
            rule, lines, expected = cases[row["Construct"]]
            full, hit = row["Profile"] == "full", row["Scope"] == "hit"
            opts = ["--full"] if full else []
            opts += ["--rule", rule, "--lines", "a.c:" + (lines if hit else "1"), "a.c"]
            result = run(root, "list", *opts)
            report = json.loads(result.stdout)
            actual = sorted((m["original"], m["replacement"]) for m in report["findings"])
            want = expected if hit and (full or row["Construct"] == "wide") else []
            assert actual == want and not report["scan"]["parse_errors"], (row, result.stderr, report)
            if want:
                result = run(root, "analyze", *opts)
                findings = json.loads(result.stdout)["findings"]
                assert result.returncode == 0 and len(findings) == len(want), result
                assert all(m["verdict"] == "killed" and m["evidence"] == "source-replay" for m in findings), result

    (root / "a.c").write_text(source.replace("unsigned __int128", "__int128"))
    result = run(root, "list", "--rule", "comparison-boundary", "--lines", "a.c:10", "a.c")
    assert [m["replacement"] for m in json.loads(result.stdout)["findings"]] == ["elapsed <= 1000000000U"], result

    (root / "a.c").write_text("""#include <stdbool.h>
#define PASS(x) x
#define YES true
void sink(bool);
void f(void) {
  (void)sizeof((sink(true), 1));
  sink(YES);
  PASS(sink(false));
  bool flag;
  flag = YES;
}
""")
    result = run(root, "list", "--full", "a.c")
    assert not json.loads(result.stdout)["findings"], result

    (root / "a.c").write_text('typedef int owner_type;\n#include "part.inc"\nint main(void) { return 0; }\n')
    (root / "part.inc").write_text("static owner_type item;\n")
    result = run(root, "analyze", "--include-headers", "--lines", "part.inc:1", "part.inc")
    report = json.loads(result.stdout)
    assert result.returncode == 0 and report["scan"]["parse_errors"] == 0, result
    assert not report["findings"] and "part.inc scans in translation unit a.c" in result.stderr, result
    result = run(root, "list", "--lines", "part.inc:1", "part.inc")
    assert result.returncode == 1 and "owner_type" in result.stderr and "part.inc:1" in result.stderr, result
print("[cli] Boolean arguments, statement removal, wide comparisons and fragment diagnostics verified.")
