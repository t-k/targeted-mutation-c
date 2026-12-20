"""Linux: place a unique header beside a private copy of libclang."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

if not sys.platform.startswith("linux"):
    sys.exit(0)
binary = Path(sys.argv[1]).resolve()
for lib in sorted(Path("/usr/lib").glob("llvm*/lib/libclang.so"), reverse=True):
    version = re.fullmatch(r"llvm-?(\d+)", lib.parents[1].name)
    if version and int(version[1]) >= 18:
        break
else:
    print("Skipping builtin layout test (no versioned LLVM development tree)")
    sys.exit(0)

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    private = root / "libclang.so"
    shutil.copyfile(lib, private)
    env = dict(os.environ, TMT_LIBCLANG=str(private))
    name = "tmt_private_builtin.h"
    for major in (version[1], "99"):
        inc = root / "clang" / major / "include"
        inc.mkdir(parents=True)
        (inc / "stddef.h").touch()
        (inc / name).write_text("#define SELECTED " + major + "\n")
    override = root / "override/include"
    override.mkdir(parents=True)
    (override / name).write_text("#define SELECTED 42\n")

    def scan(flags, expected, missing=False):
        (root / "a.c").write_text(f"#include <{name}>\n#if SELECTED != {expected}\n#error order\n#endif\nint f(int x){{return x < 4;}}\n")
        args = [arg for flag in flags for arg in ("--parse-arg", str(flag))]
        run = subprocess.run([binary, "list", "--no-config", "--source-only", "--format", "json", *args, "a.c"],
                             cwd=root, env=env, text=True, capture_output=True)
        report = json.loads(run.stdout)
        assert bool(report["scan"]["parse_errors"]) == missing, (flags, run.stderr, report)

    scan([], version[1])
    scan(["-I", override], 42)
    builtin = root / "clang" / version[1] / "include"
    (root / "alias").symlink_to(builtin)
    scan(["-I" + str(builtin), "-I", override], version[1])
    scan(["-I", "alias", "-I", override], version[1])
    scan(["-idirafter", override], 42)
    scan(["-resource-dir", override.parent], 42)
    scan(["-resource-dir=" + str(override.parent)], 42)
    for flag in ("-nostdinc", "-nobuiltininc"):
        scan([flag], version[1], True)
    (root / "clang" / version[1] / "include" / name).unlink()
    scan([], "99", True)
