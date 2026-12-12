"""Source-only scans must see the current compiler invocation without instrumentation."""
import csv
import json
from pathlib import Path
import subprocess
import sys

tmtc, scratch, table = sys.argv[1:]


def check(root, row):
    root.mkdir()
    (root / "inc dir").mkdir()
    (root / "inc dir/pal.h").write_text("#define LIMIT 6\n")
    (root / "sub").mkdir()
    target = "server.c" if row["Target"] == "source" else "server.h"
    body = (
        '#include <pal.h>\n'
        '#if MODE == 1\n'
        'int hit(int x) { return x >= LIMIT; }\n'
        '#elif MODE == 2\n'
        'int hit(int x) { return x > LIMIT - 1; }\n'
        '#else\n#error missing mode\n#endif\n'
    )
    (root / target).write_text(body.replace("x >=", "x <").replace("x >", "x <"))
    prefix = '#include "server.h"\n' if target.endswith(".h") else ""
    (root / "server.c").open("a").write(prefix + "int main(void) { return !hit(6) || hit(5); }\n")
    (root / "a.c").write_text("int unused;\n")
    for args in (["init", "-q"], ["add", "."], ["-c", "user.name=test", "-c", "user.email=test@example.org",
                                               "-c", "commit.gpgsign=false", "commit", "-qm", "base"]):
        subprocess.run(["git", *args], cwd=root, check=True)
    path = root / target
    path.write_text(body + path.read_text().split("#endif\n")[1])
    build = "make -j 2 app"
    recipe = "$(CC) -std=c11 -DMODE=1 -I 'inc dir' server.c -o app"
    if row["Build"] == "subdir":
        recipe = "cd sub && $(CC) -std=c11 -DMODE=1 -I '../inc dir' ../server.c -o ../app"
    elif row["Build"] == "bypass":
        recipe = recipe.replace("$(CC)", "cc")
    (root / "Makefile").write_text(
        "app: server.c " + target + "\n\t$(CC) -DMODE=3 -c a.c -o a.o\n\t" + recipe + "\n"
    )
    cmd = [tmtc, "analyze", "--no-config", "--dir", str(root), "--source-only", "--since", "HEAD",
           "--undo-changes", "--build-cmd", build, "--test-cmd", "./app", "--format", "json", target]
    override = row["Override"] == "yes"
    if override:
        cmd += ["--parse-arg", "-UMODE", "--parse-arg", "-DMODE=2"]
        if row["Build"] == "bypass":
            cmd += ["--parse-arg", "-Iinc dir"]
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    report = json.loads(result.stdout)
    ctx = row, result.stderr, report
    if row["Build"] == "bypass" and not override:
        assert result.returncode != 0 and "pal.h" in str(report), ctx
        assert "--parse-arg" in result.stderr, ctx
        return
    assert result.returncode in (0, 2) and report["evaluation"] == "complete", ctx
    assert ("inherits build arguments from server.c" in result.stderr) == (row["Build"] != "bypass"), ctx
    assert "-DMODE=3" not in result.stderr, ctx
    assert report["summary"]["source_replays"] == report["summary"]["mutants_total"], ctx
    assert any(f["rule"] == "pr-revert" and f["verdict"] == "killed" for f in report["findings"]), ctx
    expected = "x > LIMIT - 1" if override else "x >= LIMIT"
    assert any(f["original"] == expected for f in report["findings"]), ctx


with open(table) as cases:
    for i, row in enumerate(csv.DictReader(cases, delimiter="\t")):
        check(Path(scratch) / str(i), row)
print("[cli] Source-only build contexts verified.")
