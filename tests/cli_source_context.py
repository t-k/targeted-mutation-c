"""Source-only scans must see the current compiler invocation without instrumentation."""
import csv
import json
import os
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
    with (root / "server.c").open("a") as server:
        server.write(prefix + "int main(void) { return !hit(6) || hit(5); }\n")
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
    env = os.environ.copy()
    if row["Build"] == "subdir" and target == "server.c":
        (root / "sub/alias.c").symlink_to("../server.c")
        (root / "sub/local.h").write_text("#include <pal.h>\n")
        path.write_text(path.read_text().replace("<pal.h>", '"local.h"'))
        recipe = recipe.replace("../server.c", "alias.c")
    if row["Build"] == "make" and row["Override"] == "yes":
        wrapper = root / "compiler.sh"
        wrapper.write_text('#!/bin/sh\nif [ "$1" = "-fbogus-tmt-flag" ]; then shift; fi\nexec cc "$@"\n')
        wrapper.chmod(0o755)
        env["TMT_REAL_CC"] = "./compiler.sh"
        recipe = recipe.replace("$(CC)", "$(CC) -fbogus-tmt-flag")
    (root / "Makefile").write_text(
        "app: server.c " + target + "\n"
        "\ttest ! -f compiler || grep -Fxq '$(CC)' compiler\n"
        "\techo '$(CC)' > compiler\n\t$(CC) -DMODE=3 -c a.c -o a.o\n\t" + recipe + "\n"
    )
    cmd = [tmtc, "analyze", "--no-config", "--dir", str(root), "--source-only", "--since", "HEAD",
           "--undo-changes", "--build-cmd", build, "--test-cmd", "./app", "--format", "json", target]
    work = "work" + root.name
    cmd += ["--work-dir", work if row["Build"] == "subdir" else str(root.parent / work)]
    override = row["Override"] == "yes"
    if override:
        cmd += ["--parse-arg", "-UMODE", "--parse-arg", "-DMODE=2"]
        if row["Build"] == "bypass":
            cmd += ["--parse-arg", "-Iinc dir"]
    result = subprocess.run(cmd, cwd=root.parent, env=env, capture_output=True, text=True, timeout=120)
    report = json.loads(result.stdout)
    ctx = row, result.stderr, report
    if row["Build"] == "bypass" and not override:
        assert result.returncode != 0 and "pal.h" in str(report), ctx
        assert "--parse-arg" in result.stderr, ctx
        return
    assert result.returncode in (0, 2) and report["evaluation"] == "complete", ctx
    place = "scans in translation unit" if target == "server.h" else "inherits build arguments from"
    assert (place + " server.c" in result.stderr) == (row["Build"] != "bypass"), ctx
    assert report["scan"]["parse_errors"] == 0, ctx
    assert "-DMODE=3" not in result.stderr, ctx
    assert report["summary"]["source_replays"] == report["summary"]["mutants_total"], ctx
    assert any(f["rule"] == "pr-revert" and f["verdict"] == "killed" for f in report["findings"]), ctx
    expected = "x > LIMIT - 1" if override else "x >= LIMIT"
    assert any(f["original"] == expected for f in report["findings"]), ctx
    if row == {"Target": "source", "Build": "make", "Override": "no"}:
        # An up-to-date Make target supplies no new compile. The recorded one describes its output.
        warm = subprocess.run(cmd, cwd=root.parent, env=env, capture_output=True, text=True, timeout=120)
        assert json.loads(warm.stdout)["scan"]["parse_errors"] == 0, warm
        assert "compiled by an earlier build" in warm.stderr, warm


with open(table) as cases:
    for i, row in enumerate(csv.DictReader(cases, delimiter="\t")):
        check(Path(scratch) / str(i), row)
print("[cli] Source-only build contexts verified.")
