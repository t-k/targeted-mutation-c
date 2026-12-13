"""Check C++ header ownership, method boundaries and nested clamp hints."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def findings(root, mode, *args):
    p = subprocess.run([sys.argv[1], mode, "--dir", str(root), "--no-config", "--format=json",
                        "--rule", "comparison-boundary", *args], capture_output=True, text=True)
    assert p.returncode in (0, 2), (p.stdout, p.stderr)
    report = json.loads(p.stdout)
    assert not report["scan"]["parse_errors"], p.stderr
    return report["findings"]


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "a.hpp").write_text(
        "#include <cstddef>\nusing Wide = unsigned __int128;\n"
        "bool f(unsigned a,unsigned b,unsigned n,unsigned m){return Wide(a)+n <= b || Wide(b)+m <= a;}\n")
    wide = findings(root, "list", "--parse-arg=-xc++", "--parse-arg=-std=c++17", "a.hpp")
    assert len(wide) == 2 and all(" <= " in m["original"] for m in wide), wide
    (root / "inc").mkdir()
    (root / "inc/config.hpp").write_text("using Number = unsigned;\n")
    (root / "bridge.h").write_text('#include "target.h"\n')
    with Path("verification/pict/cxx.tsv").open() as table:
        for row in csv.DictReader(table, delimiter="\t"):
            member = row["Function"] == "member"
            body = "bool hit(Number x, Number y)" + (" const" if member else "") + " {return x < y;}"
            (root / "target.h").write_text("#include <config.hpp>\n" +
                                           ("struct Test {" + body + "};" if member else body) + "\n")
            header = "bridge.h" if row["Include"] == "indirect" else "target.h"
            (root / "main.cpp").write_text(f'#include "{header}"\nint main(){{return ' +
                                           ("Test{}." if member else "") + "hit(1,1);}\n")
            opts = ["--source-only"] if row["Mode"] == "source" else []
            rows = findings(root, "analyze", *opts, "--build-cmd", "$CXX -std=c++17 -isystem inc main.cpp -o app",
                            "--test-cmd", "./app", "target.h")
            assert len(rows) == 1 and rows[0]["verdict"] == "killed", (row, rows)
    (root / "a.c").write_text(
        "unsigned f(unsigned a,unsigned b,int u){return a < b ? u ? b : a : u ? a : b;}\n"
        "unsigned g(unsigned a,unsigned b,int u){return a < b ? u ? b : a : u ? a : 0;}\n"
        "int main(void){return 0;}\n")
    rows = findings(root, "analyze", "--source-only", "--build-cmd", "$CC a.c -o app", "--test-cmd", "./app", "a.c")
    assert len(rows) == 2 and [m["line"] for m in rows if m.get("likely_equivalent")] == [1], rows
