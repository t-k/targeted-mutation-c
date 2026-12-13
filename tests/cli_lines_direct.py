"""Only files selected by both the target set and --lines get standalone scans."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile

tmtc, table = sys.argv[1:]


def check(root, row):
    src = root / "src"
    src.mkdir()
    (src / "part.inc").write_text("#ifndef OWNER\n#error requires owner\n#endif\n#define LIMIT 5\n")
    (src / "predicate.h").write_text("static inline int predicate(int x) { return x >= 5; }\n")
    (src / "main.c").write_text(
        '#define OWNER\n#include "part.inc"\n#include "predicate.h"\n'
        'int check(int x) { return x <= LIMIT; }\n'
        'int main(void) { return !check(5) || !predicate(5); }\n'
    )
    targets = {"dir": ["src"], "files": ["src/part.inc", "src/main.c", "src/predicate.h"],
               "glob": ["--include", "src/*"]}[row["Targets"]]
    mode = row["Mode"]
    cmd = [tmtc, "list" if mode == "list" else "analyze", "--no-config", "--dir", str(root),
           "--format", "json", "--rule", "comparison-boundary", *targets]
    if mode != "list":
        cmd += ["--build-cmd", "$CC src/main.c -o app", "--test-cmd", "./app"]
    if mode == "source":
        cmd += ["--source-only"]
    if row["Ranges"] == "fragment":
        cmd += ["--lines", "src/part.inc:2"]
    elif row["Ranges"] == "mixed":
        cmd += ["--lines", "./src/main.c:1", "--lines", "src/main.c:4", "--lines", "src/predicate.h:1"]
    else:
        cmd += ["--lines", "src/*.h:1"]
    result = subprocess.run(cmd, text=True, capture_output=True, timeout=120)
    report = json.loads(result.stdout)
    ctx = row, result.returncode, result.stderr, report
    if row["Ranges"] == "fragment":
        if mode == "list":
            assert result.returncode == 1 and "part.inc" in result.stderr, ctx
        else:
            assert result.returncode == 0 and report["scan"]["parse_errors"] == 0, ctx
            assert not report["findings"] and "src/part.inc scans in translation unit src/main.c" in result.stderr, ctx
        return
    assert result.returncode == 0 and report["scan"]["parse_errors"] == 0, ctx
    expected = {("src/predicate.h", 1)}
    if row["Ranges"] == "mixed":
        expected.add(("src/main.c", 4))
    assert {(f["file"], f["line"]) for f in report["findings"]} == expected, ctx
    if mode != "list":
        assert report["summary"]["killed"] == len(expected), ctx
    else:
        assert report["scan"]["files_scanned"] == len(expected), ctx


with open(table) as cases:
    for row in csv.DictReader(cases, delimiter="\t"):
        with tempfile.TemporaryDirectory() as tmp:
            check(Path(tmp), row)
print("[cli] --lines standalone scan selection verified.")
