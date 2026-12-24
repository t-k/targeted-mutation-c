#!/usr/bin/env python3
"""Instrumented sources keep the source's own feature-test macros.

tmt-cc prepends the runtime header to every instrumented translation unit. When that header
included a system header, the C library fixed its feature-test macros before the source's own
`#define _POSIX_C_SOURCE` was seen, so POSIX declarations disappeared. GCC 14 and later reject
the resulting implicit declarations, the instrumented compile failed and the run ended
incomplete (exit 3).

The source below fails to compile if any system header was read before its first line, which
checks the property on every platform, and uses nanosleep (hidden by glibc under -std=c11 unless
_POSIX_C_SOURCE is defined first).

Usage: cli_instrumented_feature_macros.py <tmtc> <scratch dir>
"""
import json
import os
import shutil
import subprocess
import sys

tmtc, scratch = sys.argv[1], sys.argv[2]

PROG = r"""#if defined(INT32_MAX) || defined(UINT64_C) || defined(EXIT_SUCCESS) || defined(true)
#error "a system header was included before the first line of the source"
#endif
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include "tmt_c_rt.h"
#include "tmt_c_rt.h"
_Static_assert(sizeof(tmt_rt_slot) > 0, "missing runtime slot");

int at_least(int x, int k) { return x >= k; }

int main(void) {
  struct timespec ts = { 0, 1000000L };
  nanosleep(&ts, NULL);
  return (at_least(4, 5) == 0 && at_least(5, 5) == 1 && at_least(6, 5) == 1) ? 0 : 1;
}
"""

FLAGS = "-std=c11 -Werror=implicit-function-declaration"
BUILDS = {
    # one command compiles and links (tmt-cc splits the compile)
    "link": f"$CC {FLAGS} prog.c -o prog_bin",
    # separate compile and link
    "compile": f"$CC {FLAGS} -c prog.c -o prog.o && $CC prog.o -o prog_bin",
}

for name, build in BUILDS.items():
    proj = os.path.join(scratch, name)
    os.makedirs(proj)
    shutil.copyfile(os.path.join(os.path.dirname(__file__), "../src/runtime/tmt_c_rt.h"), os.path.join(proj, "tmt_c_rt.h"))
    with open(os.path.join(proj, "prog.c"), "w") as f:
        f.write(PROG)
    res = subprocess.run([tmtc, "analyze", "--dir", proj, "--no-config", "--build-cmd", build,
                          "--test-cmd", "./prog_bin", "--format", "json", "--quiet", "--exclude-rule", "logical-op", "--exclude-rule",
                          "logical-operand", "prog.c"],
                         capture_output=True, text=True, timeout=300)
    ctx = f"{name}: rc={res.returncode} stderr={res.stderr} stdout={res.stdout[:2000]}"
    assert res.returncode == 0, ctx
    rep = json.loads(res.stdout)
    assert rep["summary"]["mutants_total"] >= 3, ctx
    assert rep["summary"]["killed"] == rep["summary"]["mutants_total"], ctx
    assert rep["summary"]["probe_replays"] > 0, ctx
print("[cli] S18 instrumented sources keep their own feature-test macros (link and compile builds).")
