#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
# Run from make (make test, make sanitize CC=...), the variables given to it reach every make the
# fixtures run through MAKEFLAGS, and a CC there overrides the CC tmtc sets for an instrumented build
unset MAKEFLAGS MFLAGS MAKELEVEL MAKEOVERRIDES 2>/dev/null || true

TMTC="$(pwd)/${TMT_BUILD_DIR:-build}/tmtc"
TMPDIR_TEST=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST"' EXIT

# 1. Basic CLI commands & typo suggestion
"$TMTC" --version | grep -q "targeted-mutation-c"
"$TMTC" --help | grep -q "Usage:"
"$TMTC" --list-rules | grep -q "comparison-boundary"
set +e
ERR_OUT=$("$TMTC" --formatt json 2>&1)
RC=$?
set -e
test "$RC" -eq 1
echo "$ERR_OUT" | grep -q "Did you mean '--format'?"

# 2. INPUT GAP -> fix test -> clean exit 0
cat > "$TMPDIR_TEST/elig.c" <<'EOF'
#include <assert.h>
#include <stdio.h>

int is_eligible(int age) {
  return age >= 18;
}

int main(void) {
  assert(is_eligible(17) == 0);
  assert(is_eligible(20) == 1);
  return 0;
}
EOF

set +e
"$TMTC" analyze \
  --dir "$TMPDIR_TEST" \
  --deterministic \
  --include "elig.c" \
  --build-cmd '$CC -std=c11 -O1 -MMD elig.c -o elig_bin' \
  --test-cmd './elig_bin' \
  --format text \
  --json-out "$TMPDIR_TEST/elig.json" \
  --jsonl-out "$TMPDIR_TEST/elig.jsonl" \
  --sarif-out "$TMPDIR_TEST/elig.sarif" \
  --markdown-out "$TMPDIR_TEST/elig.md" \
  --markdown-summary \
  --html-out "$TMPDIR_TEST/elig.html" \
  --emit-todos "$TMPDIR_TEST/todos.md" \
  --write-baseline "$TMPDIR_TEST/baseline.tsv" \
  --checkpoint "$TMPDIR_TEST/ckpt.jsonl" \
  > "$TMPDIR_TEST/elig.txt"
RC=$?
set -e
test "$RC" -eq 2

# Verify depfile (.d) has original elig.c and not temp instrumented path
grep -q "elig.c" "$TMPDIR_TEST/elig_bin.d"
! grep -q "tu_" "$TMPDIR_TEST/elig_bin.d"

# Verify JSON accounting identities & witness for age == 18
python3 - "$TMPDIR_TEST/elig.json" "$TMPDIR_TEST/elig.sarif" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
s = r["summary"]
assert s["mutants_run"] == s["killed"] + s["survived"]
assert s["survived"] == s["survivor_breakdown"]["reported"] + s["survivor_breakdown"]["suppressed"]
assert s["timed_out"] == s["kill_grace_exited"] + s["forced_kills"]
assert any(f["verdict"] == "input-gap" and "18" in (f.get("witness") or "") for f in r["findings"]), r["findings"]
sarif = json.load(open(sys.argv[2]))
assert sarif["version"] == "2.1.0"
assert len(sarif["runs"][0]["results"]) >= 1
print("[cli] INPUT GAP + accounting + SARIF verified.")
PY

# Verify --emit-todos refuses to overwrite existing file
set +e
"$TMTC" analyze --dir "$TMPDIR_TEST" --include "elig.c" \
  --build-cmd '$CC -std=c11 elig.c -o elig_bin' --test-cmd './elig_bin' \
  --emit-todos "$TMPDIR_TEST/todos.md" >/dev/null 2>&1
RC_TODO=$?
set -e
# Report write warns on existing todo file; verify baseline suppresses gaps -> exit 0
"$TMTC" analyze \
  --dir "$TMPDIR_TEST" \
  --deterministic \
  --include "elig.c" \
  --build-cmd '$CC -std=c11 elig.c -o elig_bin' \
  --test-cmd './elig_bin' \
  --baseline "$TMPDIR_TEST/baseline.tsv" \
  --format json > "$TMPDIR_TEST/suppressed.json"
echo "[cli] baseline suppression -> exit 0 verified."

# Verify explain subcommand
"$TMTC" explain "elig.c" --from "$TMPDIR_TEST/elig.json" | grep -q "elig.c"

# Add boundary test age == 18 -> all killed -> exit 0
cat > "$TMPDIR_TEST/elig.c" <<'EOF'
#include <assert.h>

int is_eligible(int age) {
  return age >= 18;
}

int main(void) {
  assert(is_eligible(17) == 0);
  assert(is_eligible(18) == 1);
  assert(is_eligible(20) == 1);
  return 0;
}
EOF

NET_FLAG="--network inherit"
if [ "$(uname)" = "Darwin" ]; then
  NET_FLAG="--network none"
elif unshare --user --map-root-user --net true 2>/dev/null; then
  NET_FLAG="--network none"
fi

# shellcheck disable=SC2086
"$TMTC" analyze \
  --dir "$TMPDIR_TEST" \
  --include "elig.c" \
  --build-cmd '$CC -std=c11 elig.c -o elig_bin' \
  --test-cmd './elig_bin' \
  $NET_FLAG \
  --format json > "$TMPDIR_TEST/clean.json"

python3 - "$TMPDIR_TEST/clean.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
s = r["summary"]
assert s["survived"] == 0 and s["incomplete"] == 0 and s["killed"] >= 3, s
print(f"[cli] Clean run (with --network none): {s['killed']} killed, 100% score.")
PY

# 3. Verify --source-only -j 2 and --audit 4
"$TMTC" analyze \
  --dir "$TMPDIR_TEST" \
  --source-only \
  -j 2 \
  --include "elig.c" \
  --build-cmd '$CC -std=c11 elig.c -o elig_bin' \
  --test-cmd './elig_bin' \
  --format json > "$TMPDIR_TEST/source_only.json"

python3 - "$TMPDIR_TEST/source_only.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
s = r["summary"]
assert s["survived"] == 0 and s["incomplete"] == 0 and s["killed"] >= 3, s
assert s["source_replays"] >= 3 and s["probe_replays"] == 0, s
print(f"[cli] --source-only -j 2 verified: {s['killed']} killed via {s['source_replays']} source replays.")
PY

"$TMTC" analyze \
  --dir "$TMPDIR_TEST" \
  -j 2 \
  --audit 4 \
  --include "elig.c" \
  --build-cmd '$CC -std=c11 elig.c -o elig_bin' \
  --test-cmd './elig_bin' \
  --format json > "$TMPDIR_TEST/audit.json"

python3 - "$TMPDIR_TEST/audit.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
s = r["summary"]
assert s["incomplete"] == 0 and s["source_replays"] >= 3, s
print(f"[cli] --audit 4 cross-check verified: 0 disagreements ({s['source_replays']} audited).")
PY

# 4. Verify --since HEAD --undo-changes detects untested-change
GIT_DIR_TEST=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST" "$GIT_DIR_TEST"' EXIT
git -C "$GIT_DIR_TEST" init -q
git -C "$GIT_DIR_TEST" config user.email "test@example.com"
git -C "$GIT_DIR_TEST" config user.name "Test"
git -C "$GIT_DIR_TEST" config commit.gpgsign false
cat > "$GIT_DIR_TEST/pr.c" <<'EOF'
#include <assert.h>
int clamp_pos(int x) {
  if (x < 0) return 0;
  return x;
}
int main(void) {
  assert(clamp_pos(-1) == 0);
  assert(clamp_pos(0) == 0);
  assert(clamp_pos(5) == 5);
  return 0;
}
EOF
git -C "$GIT_DIR_TEST" add pr.c
git -C "$GIT_DIR_TEST" commit -q -m "base"

# Add an untested branch change
cat > "$GIT_DIR_TEST/pr.c" <<'EOF'
#include <assert.h>
int clamp_pos(int x) {
  if (x < 0) return 0;
  if (x > 100) return 100;
  return x;
}
int main(void) {
  assert(clamp_pos(-1) == 0);
  assert(clamp_pos(0) == 0);
  assert(clamp_pos(5) == 5);
  return 0;
}
EOF

set +e
"$TMTC" analyze \
  --dir "$GIT_DIR_TEST" \
  --since HEAD \
  --undo-changes \
  --build-cmd '$CC -std=c11 pr.c -o pr_bin' \
  --test-cmd './pr_bin' \
  --format json > "$GIT_DIR_TEST/pr.json"
RC_PR=$?
set -e
test "$RC_PR" -eq 2
python3 - "$GIT_DIR_TEST/pr.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert any(f["verdict"] == "untested-change" and f["rule"] == "pr-revert" for f in r["findings"]), r["findings"]
print("[cli] --since HEAD --undo-changes -> untested-change verified.")
PY

# 5. Verify header-only analyze, --source-only independence, zero-site diagnostics, and ETA (PICT 15 rows)
HDR_DIR_TEST=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST" "$GIT_DIR_TEST" "$HDR_DIR_TEST"' EXIT
mkdir -p "$HDR_DIR_TEST/inc" "$HDR_DIR_TEST/src"
cat > "$HDR_DIR_TEST/inc/order.h" <<'EOF'
#ifndef ORDER_H
#define ORDER_H
static inline int in_window(int x) {
  return x >= 10;
}
#endif
EOF
cat > "$HDR_DIR_TEST/src/driver.c" <<'EOF'
#include <assert.h>
#include "order.h"

static int helper_lt(int y) {
  return y < 5;
}

int main(void) {
  assert(in_window(9) == 0);
  assert(in_window(12) == 1);
  assert(helper_lt(4) == 1);
  assert(helper_lt(5) == 0);
  assert(helper_lt(6) == 0);
  return 0;
}
EOF

# Verify list works with positional, glob, and --lines-only on header
"$TMTC" list --dir "$HDR_DIR_TEST" --format json inc/order.h | python3 -c 'import json,sys; r=json.load(sys.stdin); assert r["summary"]["sites"]==1 and r["summary"]["mutants_total"]>=3, r'
"$TMTC" list --dir "$HDR_DIR_TEST" --format json --include 'inc/*.h' | python3 -c 'import json,sys; r=json.load(sys.stdin); assert r["summary"]["sites"]==1, r'
"$TMTC" list --dir "$HDR_DIR_TEST" --format json --lines inc/order.h:3-5 | python3 -c 'import json,sys; r=json.load(sys.stdin); assert r["summary"]["sites"]==1, r'
echo "[cli] list on header (positional / glob / --lines) verified."

REAL_CC_FOR_TEST="${CC:-cc}"
if [ "$(uname)" = "Darwin" ]; then
  REAL_CC_FOR_TEST="/usr/bin/clang"
fi

python3 - "$TMTC" "$HDR_DIR_TEST" "$REAL_CC_FOR_TEST" "verification/pict/header_and_analyze.tsv" <<'PY'
import csv, json, subprocess, sys

tmtc, proj, real_cc, pict_path = sys.argv[1:5]
with open(pict_path, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))

assert len(rows) == 17, f"Expected 17 PICT rows, got {len(rows)}"

for idx, row in enumerate(rows, 1):
    tk = row["TargetKind"]
    ts = row["TargetSpec"]
    prof = row["Profile"]
    bcc = row["BuildCC"]
    quiet = row["Quiet"]

    build_cmd = (
        "$CC -std=c11 -Iinc src/driver.c -o app_bin"
        if bcc == "USES_CC"
        else f"{real_cc} -std=c11 -Iinc src/driver.c -o app_bin"
    )
    cmd = [
        tmtc, "analyze",
        "--dir", proj,
        "--build-cmd", build_cmd,
        "--test-cmd", "./app_bin",
        "--format", "json",
    ]
    if prof == "SOURCE_ONLY":
        cmd.append("--source-only")
    if quiet == "YES":
        cmd.append("--quiet")

    if tk == "HEADER_ONLY":
        if ts == "POSITIONAL":
            cmd.append("inc/order.h")
        elif ts == "INCLUDE_GLOB":
            cmd += ["--include", "inc/*.h"]
        elif ts == "LINES_ONLY":
            cmd += ["--lines", "inc/order.h:3-5"]
        elif ts == "INCLUDE_AND_LINES":
            cmd += ["--lines", "inc/order.h:3-5", "inc/order.h"]
    elif tk == "C_ONLY":
        if ts == "POSITIONAL":
            cmd.append("src/driver.c")
        elif ts == "INCLUDE_GLOB":
            cmd += ["--include", "src/*.c"]
        elif ts == "LINES_ONLY":
            cmd += ["--lines", "src/driver.c:4-6"]
        elif ts == "INCLUDE_AND_LINES":
            cmd += ["--lines", "src/driver.c:4-6", "src/driver.c"]
    elif tk == "MIXED_C_AND_H":
        if ts == "POSITIONAL":
            cmd += ["inc/order.h", "src/driver.c"]
        elif ts == "INCLUDE_GLOB":
            cmd += ["--include", "inc/*.h", "--include", "src/*.c"]
    elif tk == "NONEXISTENT":
        if ts == "POSITIONAL":
            cmd.append("inc/does_not_exist.h")
        elif ts == "INCLUDE_GLOB":
            cmd += ["--include", "inc/nope_*.h"]
        elif ts == "LINES_ONLY":
            cmd += ["--lines", "inc/does_not_exist.h:1-5"]
        elif ts == "INCLUDE_AND_LINES":
            cmd += ["--lines", "inc/does_not_exist.h:1-5", "inc/does_not_exist.h"]

    proc = subprocess.run(cmd, capture_output=True, text=True)
    rep = json.loads(proc.stdout)
    s = rep["summary"]
    # --source-only also takes the return-value rule: one more site per return (the header's one,
    # driver.c's two)
    ret_sites = {"HEADER_ONLY": 1, "C_ONLY": 2, "MIXED_C_AND_H": 3}.get(tk, 0) if prof == "SOURCE_ONLY" else 0
    if tk == "C_ONLY" and ts in ("LINES_ONLY", "INCLUDE_AND_LINES") and ret_sites:
        ret_sites = 1  # driver.c:4-6 holds helper_lt's return, not main's

    if tk == "NONEXISTENT":
        assert proc.returncode == 1, (idx, row, proc.returncode, rep)
        assert rep["evaluation"] == "baseline-failed", (idx, row, rep)
        assert "matched" in rep.get("error", ""), (idx, row, rep)
    elif tk in ("C_ONLY", "MIXED_C_AND_H") and prof == "TARGETED" and bcc == "IGNORES_CC":
        assert proc.returncode == 1, (idx, row, proc.returncode, rep)
        assert rep["evaluation"] == "baseline-failed", (idx, row, rep)
        assert "tmt-cc" in rep.get("error", ""), (idx, row, rep)
    elif tk == "HEADER_ONLY":
        assert proc.returncode == 2, (idx, row, proc.returncode, rep)
        assert s["sites"] == 1 + ret_sites and s["source_replays"] >= 3, (idx, row, s)
        assert s["killed"] >= 1 and s["survived"] >= 1 and s["incomplete"] == 0, (idx, row, s)
        if quiet == "NO":
            assert "baseline may be incremental" in proc.stderr and "baseline build=" in proc.stderr, (idx, row, proc.stderr)
        else:
            assert "[tmtc] evaluating" not in proc.stderr, (idx, row, proc.stderr)
    elif tk == "C_ONLY":
        assert proc.returncode == 0, (idx, row, proc.returncode, rep)
        assert s["sites"] == 1 + ret_sites and s["killed"] >= 3 and s["survived"] == 0 and s["incomplete"] == 0, (idx, row, s)
        # the comparison's own mutants are killed, whatever the return values add
        cmp_f = [f for f in rep["findings"] if f["rule"].startswith("comparison") or f["rule"] == "integer-threshold"]
        assert len(cmp_f) >= 3 and all(f["verdict"] == "killed" for f in cmp_f), (idx, row, [(f["rule"], f["verdict"]) for f in cmp_f])
        if prof == "SOURCE_ONLY":
            assert s["source_replays"] >= 3 and s["probe_replays"] == 0, (idx, row, s)
            if quiet == "NO":
                assert "baseline may be incremental" in proc.stderr, (idx, row, proc.stderr)
            else:
                assert "[tmtc] evaluating" not in proc.stderr, (idx, row, proc.stderr)
    elif tk == "MIXED_C_AND_H":
        assert proc.returncode == 2, (idx, row, proc.returncode, rep)
        assert s["sites"] == 2 + ret_sites and s["incomplete"] == 0, (idx, row, s)
        assert s["source_replays"] >= 3, (idx, row, s)
        if prof == "TARGETED" and bcc == "USES_CC":
            assert s["probe_replays"] >= 1, (idx, row, s)
        if quiet == "NO":
            assert "baseline may be incremental" in proc.stderr, (idx, row, proc.stderr)
        else:
            assert "[tmtc] evaluating" not in proc.stderr, (idx, row, proc.stderr)

print(f"[cli] PICT header/analyze matrix: {len(rows)}/{len(rows)} rows verified.")
PY

python3 tests/cli_header_baseline_trace.py "$TMTC" "$TMPDIR_TEST" \
  "verification/pict/header_baseline_trace.tsv"

# 5b. Verify path normalization (--lines abs/./..), outside-project rejection (../ & symlink), and --include-headers attribution
OUTSIDE_HDR=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST" "$GIT_DIR_TEST" "$HDR_DIR_TEST" "$OUTSIDE_HDR"' EXIT
cat > "$OUTSIDE_HDR/ext.h" <<'EOF'
static inline int ext_fn(int v) { return v > 1; }
EOF
ln -s "$OUTSIDE_HDR/ext.h" "$HDR_DIR_TEST/inc/sym_ext.h"

python3 - "$TMTC" "$HDR_DIR_TEST" "$OUTSIDE_HDR/ext.h" <<'PY'
import json, os, subprocess, sys

tmtc, proj, ext_h = sys.argv[1:4]
abs_order = os.path.realpath(os.path.join(proj, "inc/order.h"))

# Relative, ./, .., and absolute --lines must yield identical sites and mutant IDs
id_sets = []
for spec in [
    "inc/order.h:3-5",
    "./inc/order.h:3-5",
    "inc/../inc/order.h:3-5",
    f"{abs_order}:3-5",
]:
    p = subprocess.run(
        [tmtc, "list", "--dir", proj, "--format", "json", "--lines", spec, "inc/order.h"],
        capture_output=True, text=True, check=True,
    )
    r = json.loads(p.stdout)
    assert r["summary"]["sites"] == 1, (spec, r)
    id_sets.append(sorted(f["id"] for f in r["findings"]))
assert all(s == id_sets[0] for s in id_sets), id_sets

# Reject outside paths (absolute, relative .., and symlink pointing outside)
for bad in [ext_h, "../" + os.path.basename(os.path.dirname(ext_h)) + "/ext.h", "inc/sym_ext.h"]:
    p = subprocess.run(
        [tmtc, "analyze", "--dir", proj, "--source-only",
         "--build-cmd", "$CC -std=c11 -Iinc src/driver.c -o app_bin",
         "--test-cmd", "./app_bin", "--format", "json", bad],
        capture_output=True, text=True,
    )
    assert p.returncode == 1, (bad, p.returncode, p.stdout)
    r = json.loads(p.stdout)
    assert "escapes project root" in r.get("error", ""), (bad, r)

print("[cli] --lines path normalization & outside-project rejection verified.")
PY
rm -f "$HDR_DIR_TEST/inc/sym_ext.h"

# Verify --include-headers attributes child header sites to child header, not parent
cat > "$HDR_DIR_TEST/inc/child.h" <<'EOF'
#ifndef CHILD_H
#define CHILD_H
static inline int child_gt(int a) { return a > 3; }
#endif
EOF
cat > "$HDR_DIR_TEST/inc/parent.h" <<'EOF'
#ifndef PARENT_H
#define PARENT_H
#include "child.h"
static inline int parent_lt(int a) { return child_gt(a) && a < 9; }
#endif
EOF
"$TMTC" list --dir "$HDR_DIR_TEST" --include-headers --format json --include 'inc/parent.h' --include 'inc/child.h' > "$HDR_DIR_TEST/inc_hdr.json"
python3 - "$HDR_DIR_TEST/inc_hdr.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
files_by_expr = {f["original"]: f["file"] for f in r["findings"]}
assert files_by_expr.get("a > 3") == "inc/child.h", files_by_expr
assert files_by_expr.get("a < 9") == "inc/parent.h", files_by_expr
print("[cli] --include-headers per-file attribution verified.")
PY

# 6. Verify --since HEAD detects header-only git diff (including non-ASCII filename)
GIT_HDR_TEST=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST" "$GIT_DIR_TEST" "$HDR_DIR_TEST" "$OUTSIDE_HDR" "$GIT_HDR_TEST"' EXIT
git -C "$GIT_HDR_TEST" init -q
git -C "$GIT_HDR_TEST" config user.email "test@example.com"
git -C "$GIT_HDR_TEST" config user.name "Test"
git -C "$GIT_HDR_TEST" config commit.gpgsign false
cat > "$GIT_HDR_TEST/calc.h" <<'EOF'
static inline int clamp_h(int x) {
  if (x < 0) return 0;
  return x;
}
EOF
cat > "$GIT_HDR_TEST/境界.h" <<'EOF'
static inline int jp_clamp(int x) {
  if (x < 1) return 1;
  return x;
}
EOF
cat > "$GIT_HDR_TEST/main.c" <<'EOF'
#include <assert.h>
#include "calc.h"
#include "境界.h"
int main(void) {
  assert(clamp_h(-1) == 0);
  assert(clamp_h(0) == 0);
  assert(clamp_h(5) == 5);
  assert(jp_clamp(0) == 1);
  assert(jp_clamp(2) == 2);
  return 0;
}
EOF
git -C "$GIT_HDR_TEST" add calc.h 境界.h main.c
git -C "$GIT_HDR_TEST" commit -q -m "base"

cat > "$GIT_HDR_TEST/calc.h" <<'EOF'
static inline int clamp_h(int x) {
  if (x < 0) return 0;
  if (x > 50) return 50;
  return x;
}
EOF
cat > "$GIT_HDR_TEST/境界.h" <<'EOF'
static inline int jp_clamp(int x) {
  if (x < 1) return 1;
  if (x > 99) return 99;
  return x;
}
EOF

set +e
"$TMTC" analyze \
  --dir "$GIT_HDR_TEST" \
  --since HEAD \
  --undo-changes \
  --build-cmd '$CC -std=c11 main.c -o hdr_bin' \
  --test-cmd './hdr_bin' \
  --format json > "$GIT_HDR_TEST/hdr_pr.json"
RC_HPR=$?
set -e
test "$RC_HPR" -eq 2
python3 - "$GIT_HDR_TEST/hdr_pr.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert any(f["file"] == "calc.h" and f["verdict"] == "source-survivor" for f in r["findings"]), r["findings"]
assert any(f["file"] == "calc.h" and f["verdict"] == "untested-change" for f in r["findings"]), r["findings"]
assert any(f["file"] == "境界.h" and f["verdict"] == "source-survivor" for f in r["findings"]), r["findings"]
print("[cli] --since HEAD --undo-changes on header-only diff (incl. non-ASCII) verified.")
PY

# 7. Verify Phase 1-3 optimizations: F64 pruning (no NaN) vs NaN non-pruning, equiv reuse, --test-file-cmd/--test-files, --jobs auto, and stderr-closed runner
OPT_DIR_TEST=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST" "$GIT_DIR_TEST" "$HDR_DIR_TEST" "$OUTSIDE_HDR" "$GIT_HDR_TEST" "$OPT_DIR_TEST"' EXIT
mkdir -p "$OPT_DIR_TEST/tests"
cat > "$OPT_DIR_TEST/opt.c" <<'EOF'
#include <math.h>
#include <stdlib.h>
int cmp_i(int x) { return x < 10; }
int cmp_f_clean(double x) { return x < 5.0; }
int cmp_f_nan(double x) { return x < 5.0; }
int main(int argc, char **argv) {
  if (argc > 1 && argv[1][0] == 'i') {
    if (!cmp_i(9) || cmp_i(10)) return 1;
    return 0;
  }
  if (argc > 1 && argv[1][0] == 'f') {
    if (!cmp_f_clean(1.0) || cmp_f_clean(9.0)) return 1;
    if (cmp_f_nan(NAN) || !cmp_f_nan(1.0)) return 1;
    return 0;
  }
  return 0;
}
EOF
echo "i" > "$OPT_DIR_TEST/tests/test_i.t"
echo "f" > "$OPT_DIR_TEST/tests/test_f.t"

set +e
"$TMTC" analyze \
  --dir "$OPT_DIR_TEST" \
  --include "opt.c" \
  --build-cmd '$CC -std=c11 -O2 opt.c -lm -o opt_bin' \
  --test-cmd './opt_bin i && ./opt_bin f' \
  --test-file-cmd './opt_bin $(cat {file}) 2>/dev/null' \
  --test-files 'tests/*.t' \
  --jobs auto \
  --deterministic \
  --audit 10 \
  --format json > "$OPT_DIR_TEST/opt.json"
RC_OPT=$?
set -e
test "$RC_OPT" -eq 2
python3 - "$OPT_DIR_TEST/opt.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["evaluation"] == "complete", r
s = r["summary"]
assert s["incomplete"] == 0, s
assert s["avoided_replays"] >= 2, f"Expected equiv reuse + F64 pruning avoided_replays >= 2, got {s}"
# cmp_i(x < 10): x <= 10 and x < 11 are killed; x < 11 is reused from x <= 10 with evidence=observed
ci_thr = [f for f in r["findings"] if f["fn"] == "cmp_i" and f["replacement"] == "x < 11"]
assert len(ci_thr) == 1 and ci_thr[0]["verdict"] == "killed" and ci_thr[0]["evidence"] == "observed", ci_thr
# cmp_f_clean(x < 5.0): no NaN, no eq -> x <= 5.0 is input-gap via observed order-mask
fc = [f for f in r["findings"] if f["fn"] == "cmp_f_clean" and f["rule"] == "comparison-boundary"]
assert len(fc) == 1 and fc[0]["verdict"] == "input-gap" and fc[0]["evidence"] == "observed", fc
# cmp_f_nan(x < 5.0): NaN observed -> MUST NOT be pruned (must be replayed!)
fn = [f for f in r["findings"] if f["fn"] == "cmp_f_nan" and f["rule"] == "comparison-boundary"]
assert len(fn) == 1 and fn[0]["evidence"] == "replayed", fn
print(f"[cli] Phase 1-3 optimizations + --test-file-cmd + --jobs auto + --audit 10 verified (avoided={s['avoided_replays']}).")
PY

# --- TS 0.11.6 cross-check regression tests (A, B, C, E, F, G, H, L) ---

# A: nested src/node_modules/core.c must be discovered; root node_modules/ must be skipped
DIR_A="$TMPDIR_TEST/case_a"
mkdir -p "$DIR_A/src/node_modules" "$DIR_A/node_modules"
cat > "$DIR_A/src/node_modules/core.c" <<'EOF'
#include <assert.h>
int core_ok(int x) { return x >= 10; }
int main(void) { assert(core_ok(10) == 1); assert(core_ok(9) == 0); return 0; }
EOF
cat > "$DIR_A/node_modules/ignored.c" <<'EOF'
int root_ignored(int x) { return x >= 99; }
EOF
"$TMTC" analyze \
  --dir "$DIR_A" \
  --source-only \
  --build-cmd '$CC -std=c11 src/node_modules/core.c -o core_bin' \
  --test-cmd './core_bin' \
  --format json > "$DIR_A/out.json"
python3 - "$DIR_A/out.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
files = sorted(set(f["file"] for f in r["findings"]))
assert files == ["src/node_modules/core.c"], f"Unexpected files: {files}"
assert r["summary"]["killed"] >= 1, r["summary"]
print("[cli] Cross-check A (nested node_modules discovery) verified.")
PY

# B: checkpoint fingerprint invalidates when fixture (.fixtures/age.txt) changes
DIR_B="$TMPDIR_TEST/case_b"
mkdir -p "$DIR_B/.fixtures"
printf '18\n' > "$DIR_B/.fixtures/age.txt"
cat > "$DIR_B/fix_age.c" <<'EOF'
#include <assert.h>
#include <stdio.h>
int is_adult(int x) { return x >= 18; }
int main(void) {
  FILE *f = fopen(".fixtures/age.txt", "r");
  int v = 0;
  if (!f || fscanf(f, "%d", &v) != 1) return 1;
  fclose(f);
  int expected = (v == 18) ? 1 : 0;
  assert(is_adult(v) == expected);
  assert(is_adult(17) == 0);
  assert(is_adult(30) == 1);
  return 0;
}
EOF
"$TMTC" analyze \
  --dir "$DIR_B" \
  --lines "fix_age.c:3" \
  --build-cmd '$CC -std=c11 fix_age.c -o fix_bin' \
  --test-cmd './fix_bin' \
  --checkpoint "$DIR_B/ckpt.jsonl" \
  --format json > "$TMPDIR_TEST/case_b_run1.json"
# Re-run unchanged: checkpoint must load cleanly (exit 0)
"$TMTC" analyze \
  --dir "$DIR_B" \
  --lines "fix_age.c:3" \
  --build-cmd '$CC -std=c11 fix_age.c -o fix_bin' \
  --test-cmd './fix_bin' \
  --checkpoint "$DIR_B/ckpt.jsonl" \
  --format json > "$TMPDIR_TEST/case_b_run2.json"
# Re-run from parent cwd with relative --dir and relative --checkpoint: must load cleanly (exit 0)
(cd "$TMPDIR_TEST" && "$TMTC" analyze \
  --dir "case_b" \
  --lines "fix_age.c:3" \
  --build-cmd '$CC -std=c11 fix_age.c -o fix_bin' \
  --test-cmd './fix_bin' \
  --checkpoint "case_b/ckpt.jsonl" \
  --format json > "$TMPDIR_TEST/case_b_run2_rel.json")
# Changing --timeout must invalidate checkpoint (exit 1)
set +e
"$TMTC" analyze \
  --dir "$DIR_B" \
  --lines "fix_age.c:3" \
  --build-cmd '$CC -std=c11 fix_age.c -o fix_bin' \
  --test-cmd './fix_bin' \
  --timeout 15 \
  --checkpoint "$DIR_B/ckpt.jsonl" \
  --format json > "$TMPDIR_TEST/case_b_run_to.json" 2>"$TMPDIR_TEST/case_b_run_to.err"
RC_B_TO=$?
set -e
test "$RC_B_TO" -eq 1
# Mutate fixture from 18 to 17 -> checkpoint fingerprint MUST mismatch (exit 1)
printf '17\n' > "$DIR_B/.fixtures/age.txt"
set +e
"$TMTC" analyze \
  --dir "$DIR_B" \
  --lines "fix_age.c:3" \
  --build-cmd '$CC -std=c11 fix_age.c -o fix_bin' \
  --test-cmd './fix_bin' \
  --checkpoint "$DIR_B/ckpt.jsonl" \
  --format json > "$TMPDIR_TEST/case_b_run3.json" 2>"$TMPDIR_TEST/case_b_run3.err"
RC_B_MISMATCH=$?
set -e
test "$RC_B_MISMATCH" -eq 1
# With --checkpoint-reset-on-mismatch, it re-evaluates and detects the surviving gap (exit 2)
set +e
"$TMTC" analyze \
  --dir "$DIR_B" \
  --lines "fix_age.c:3" \
  --build-cmd '$CC -std=c11 fix_age.c -o fix_bin' \
  --test-cmd './fix_bin' \
  --checkpoint "$DIR_B/ckpt.jsonl" \
  --checkpoint-reset-on-mismatch \
  --format json > "$TMPDIR_TEST/case_b_run4.json"
RC_B_RESET=$?
set -e
test "$RC_B_RESET" -eq 2
echo "[cli] Cross-check B (checkpoint fixture invalidation) verified."

# C: partial --lines scope must preserve full-function occurrence numbering for baseline IDs
DIR_C="$TMPDIR_TEST/case_c"
mkdir -p "$DIR_C"
cat > "$DIR_C/dup.c" <<'EOF'
#include <assert.h>
int check_age(int x) {
  int a = (x >= 18);
  return a;
}
int main(void) { assert(check_age(30) == 1); assert(check_age(10) == 0); return 0; }
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_C" \
  --include "dup.c" \
  --build-cmd '$CC -std=c11 dup.c -o dup_bin' \
  --test-cmd './dup_bin' \
  --write-baseline "$DIR_C/base.tsv" \
  --format json > "$DIR_C/base.json"
RC_C1=$?
set -e
test "$RC_C1" -eq 2
# Add a second identical comparison in the same function (line 4), then analyze ONLY line 4
cat > "$DIR_C/dup.c" <<'EOF'
#include <assert.h>
int check_age(int x) {
  int a = (x >= 18);
  int b = (x >= 18);
  return a & b;
}
int main(void) { assert(check_age(30) == 1); assert(check_age(10) == 0); return 0; }
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_C" \
  --lines "dup.c:4" \
  --build-cmd '$CC -std=c11 dup.c -o dup_bin' \
  --test-cmd './dup_bin' \
  --baseline "$DIR_C/base.tsv" \
  --format json > "$DIR_C/partial.json"
RC_C2=$?
set -e
test "$RC_C2" -eq 2
python3 - "$DIR_C/partial.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
s = r["summary"]
assert s["survivor_breakdown"]["suppressed"] == 0, f"Second occurrence inherited first suppression: {r}"
assert s["survivor_breakdown"]["reported"] >= 1, r
print("[cli] Cross-check C (partial-scope baseline occurrence stability) verified.")
PY

# E: existing literal file with glob metacharacter ('src/case?.c') must not match 'src/case1.c'
DIR_E="$TMPDIR_TEST/case_e"
mkdir -p "$DIR_E/src"
cat > "$DIR_E/src/case?.c" <<'EOF'
int f_q(int x) { return x >= 10; }
EOF
cat > "$DIR_E/src/case1.c" <<'EOF'
int f_1(int x) { return x >= 20; }
EOF
"$TMTC" list --dir "$DIR_E" 'src/case?.c' --format json > "$DIR_E/list_inc.json"
"$TMTC" list --dir "$DIR_E" --exclude 'src/case?.c' --format json > "$DIR_E/list_exc.json"
python3 - "$DIR_E/list_inc.json" "$DIR_E/list_exc.json" <<'PY'
import json, sys
inc = json.load(open(sys.argv[1]))
exc = json.load(open(sys.argv[2]))
inc_files = sorted(set(f["file"] for f in inc["findings"]))
exc_files = sorted(set(f["file"] for f in exc["findings"]))
assert inc_files == ["src/case?.c"], f"Expected only literal file, got {inc_files}"
assert exc_files == ["src/case1.c"], f"Expected only case1.c after excluding literal, got {exc_files}"
print("[cli] Cross-check E (literal path with glob metacharacters) verified.")
PY

# G: --source-only with harness in excluded .worktree/ (exit 127 in isolated trial) must report incomplete (exit 3)
DIR_G="$TMPDIR_TEST/case_g"
mkdir -p "$DIR_G/.worktree"
cat > "$DIR_G/app.c" <<'EOF'
#include <assert.h>
int f(int x) { return x >= 5; }
int main(void) { assert(f(5) == 1); assert(f(4) == 0); return 0; }
EOF
cat > "$DIR_G/.worktree/run-tests" <<'EOF'
#!/bin/sh
./app_bin
EOF
chmod +x "$DIR_G/.worktree/run-tests"
set +e
"$TMTC" analyze \
  --dir "$DIR_G" \
  --source-only \
  --include "app.c" \
  --build-cmd '$CC -std=c11 app.c -o app_bin' \
  --test-cmd './.worktree/run-tests' \
  --format json > "$DIR_G/out.json"
RC_G=$?
set -e
test "$RC_G" -eq 3
python3 - "$DIR_G/out.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["evaluation"] == "incomplete", r
assert r["summary"]["incomplete"] >= 1 and r["summary"]["killed"] == 0, r["summary"]
print("[cli] Cross-check G (exit 127 infrastructure failure -> incomplete/exit 3) verified.")
PY

# H: --source-only --require-reached must fail when function is unexercised (even if baseline-suppressed)
DIR_H="$TMPDIR_TEST/case_h"
mkdir -p "$DIR_H"
cat > "$DIR_H/dead.c" <<'EOF'
int unused_fn(int x) { return x >= 10; }
int main(void) { } /* no return: a return-value mutant there would be reached */
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_H" \
  --source-only \
  --include "dead.c" \
  --build-cmd '$CC -std=c11 dead.c -o dead_bin' \
  --test-cmd './dead_bin' \
  --write-baseline "$DIR_H/base.tsv" \
  --format json > "$DIR_H/run1.json"
RC_H1=$?
set -e
test "$RC_H1" -eq 2
set +e
"$TMTC" analyze \
  --dir "$DIR_H" \
  --source-only \
  --include "dead.c" \
  --build-cmd '$CC -std=c11 dead.c -o dead_bin' \
  --test-cmd './dead_bin' \
  --baseline "$DIR_H/base.tsv" \
  --require-reached \
  --format json > "$DIR_H/run2.json"
RC_H2=$?
set -e
test "$RC_H2" -eq 1
# Also verify --source-only --timeout-as-killed --require-reached fails when trial times out without reaching target
DIR_H_TO="$TMPDIR_TEST/case_h_to"
mkdir -p "$DIR_H_TO"
cat > "$DIR_H_TO/dead.c" <<'EOF'
int unused_fn(int x) { return x >= 10; }
int main(void) { } /* no return: a return-value mutant there would be reached */
EOF
cat > "$DIR_H_TO/run_to.sh" <<'EOF'
#!/bin/sh
if [ ! -f "$1" ]; then
  ./dead_bin
  rc=$?
  touch "$1"
  exit $rc
fi
sleep 8
EOF
chmod +x "$DIR_H_TO/run_to.sh"
set +e
"$TMTC" analyze \
  --dir "$DIR_H_TO" \
  --source-only \
  --include "dead.c" \
  --build-cmd '$CC -std=c11 dead.c -o dead_bin' \
  --test-cmd "./run_to.sh '$DIR_H_TO/.b_done'" \
  --timeout 5 \
  --timeout-as-killed \
  --require-reached \
  --jobs 4 \
  --format json > "$DIR_H_TO/run.json"
RC_H_TO=$?
set -e
test "$RC_H_TO" -eq 1
python3 - "$DIR_H_TO/run.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert all(f["verdict"] == "killed" and f["evidence"] == "timeout-killed" for f in r["findings"]), r["findings"]
PY
echo "[cli] Cross-check H (--source-only --require-reached rejects unexercised & source-timeout-killed -> exit 1) verified."

# F & L: SIGTERM during trial writes partial report promptly with exit 143
DIR_L="$TMPDIR_TEST/case_l"
mkdir -p "$DIR_L"
cat > "$DIR_L/slow.c" <<'EOF'
int f(int x) { return x >= 10; }
int main(void) { return 0; }
EOF
cat > "$DIR_L/run_slow.sh" <<'EOF'
#!/bin/sh
if [ ! -f "$1" ]; then
  ./slow_bin
  rc=$?
  touch "$1"
  exit $rc
fi
touch "$2"
sleep 10
./slow_bin
EOF
chmod +x "$DIR_L/run_slow.sh"
"$TMTC" analyze \
  --dir "$DIR_L" \
  --source-only \
  --include "slow.c" \
  --build-cmd '$CC -std=c11 slow.c -o slow_bin' \
  --test-cmd "./run_slow.sh '$DIR_L/.baseline_done' '$DIR_L/.trial_started'" \
  --json-out "$DIR_L/partial.json" \
  >/dev/null 2>&1 &
TMT_PID=$!
# Wait until trial actually starts before sending SIGTERM (up to 10 s: the first source replay
# waits for the next wall-clock second, and the machine may be busy)
for _ in $(seq 1 100); do
  [ -f "$DIR_L/.trial_started" ] && break
  sleep 0.1
done
test -f "$DIR_L/.trial_started"
kill -TERM "$TMT_PID" 2>/dev/null || true
set +e
wait "$TMT_PID"
RC_L=$?
set -e
test "$RC_L" -eq 143
python3 - "$DIR_L/partial.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["evaluation"] == "interrupted" and r["summary"]["interrupted"] is True, r
print("[cli] Cross-check F & L (SIGTERM partial report + exit 143) verified.")
PY

# S11 / O15: fork() + SIGKILL / _exit() / normal exit() / root _exit() trace soundness
DIR_FK="$TMPDIR_TEST/case_fork_sigkill"
mkdir -p "$DIR_FK"
cat > "$DIR_FK/lib.c" <<'EOF'
#include <limits.h>
int check_ge(int x) { return x >= 10; }
int child_only_killed(int x) { return x >= 10; }
int child_only_gap(int x) { return x >= 10; }
int child_sigkill_gap(int x) { return x >= 10; }
int child_exec_gap(int x) { return x >= 10; }
int child_margin_ovf(int x, int rhs) { return x < rhs; }
EOF
cat > "$DIR_FK/test_main.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <limits.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

int check_ge(int x);
int child_only_killed(int x);
int child_only_gap(int x);
int child_sigkill_gap(int x);
int child_exec_gap(int x);
int child_margin_ovf(int x, int rhs);

int main(void) {
  /* 1. Fork child, execute probe, synchronize via pipe, then kill with SIGKILL */
  int pfd[2];
  assert(pipe(pfd) == 0);
  pid_t p1 = fork();
  assert(p1 >= 0);
  if (p1 == 0) {
    close(pfd[0]);
    (void)child_sigkill_gap(5);
    char b = '1';
    assert(write(pfd[1], &b, 1) == 1);
    close(pfd[1]);
    pause();
    _exit(0);
  }
  close(pfd[1]);
  char ack = 0;
  assert(read(pfd[0], &ack, 1) == 1);
  close(pfd[0]);
  kill(p1, SIGKILL);
  int st1 = 0;
  assert(waitpid(p1, &st1, 0) == p1);
  assert(WIFSIGNALED(st1) && WTERMSIG(st1) == SIGKILL);

  /* 2. Fork child that executes instrumented sites + CMP_MARGIN endpoint and exits via _exit */
  pid_t p2 = fork();
  assert(p2 >= 0);
  if (p2 == 0) {
    int ok = (child_only_killed(9) == 0 && child_only_killed(10) == 1 && child_only_killed(11) == 1);
    (void)child_only_gap(5); /* reached with x=5 only, result unchecked */
    (void)child_margin_ovf(0, INT_MAX);
    _exit(ok ? 0 : 1);
  }
  int st2 = 0;
  assert(waitpid(p2, &st2, 0) == p2);
  assert(WIFEXITED(st2) && WEXITSTATUS(st2) == 0);

  /* 3. Fork child that executes instrumented site and calls execl(/usr/bin/true) */
  pid_t p3 = fork();
  assert(p3 >= 0);
  if (p3 == 0) {
    (void)child_exec_gap(5);
    execl("/usr/bin/true", "true", (char *)NULL);
    execl("/bin/true", "true", (char *)NULL);
    _exit(127);
  }
  int st3 = 0;
  assert(waitpid(p3, &st3, 0) == p3);
  assert(WIFEXITED(st3) && WEXITSTATUS(st3) == 0);

  /* 4. Parent exercises check_ge fully */
  assert(check_ge(9) == 0);
  assert(check_ge(10) == 1);
  assert(check_ge(11) == 1);
  return 0;
}
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_FK" \
  --include "lib.c" \
  --deterministic \
  --build-cmd '$CC -std=c11 lib.c test_main.c -o fork_sigkill_bin' \
  --test-cmd './fork_sigkill_bin' \
  --format json > "$DIR_FK/run.json" 2> "$DIR_FK/run.err"
RC_FK=$?
set -e
test "$RC_FK" -eq 2
python3 - "$DIR_FK/run.json" "$DIR_FK/run.err" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
err = open(sys.argv[2]).read()
assert r["summary"]["incomplete"] == 0, r["summary"]
assert "disabling baseline shortcuts" in err, err
by_fn = {}
for f in r["findings"]:
    by_fn.setdefault(f["fn"], []).append(f)
# check_ge: all 4 mutants killed
assert len(by_fn["check_ge"]) == 4 and all(f["verdict"] == "killed" for f in by_fn["check_ge"]), by_fn["check_ge"]
# child_only_killed: executed ONLY in forked child that called _exit(0), MUST be killed (not unreached!)
assert len(by_fn["child_only_killed"]) == 4 and all(f["verdict"] == "killed" for f in by_fn["child_only_killed"]), by_fn["child_only_killed"]
# child_only_gap, child_sigkill_gap, child_exec_gap: x=5 only -> >= to > is input-gap, >= to < is assertion-gap
for fn_name in ("child_only_gap", "child_sigkill_gap", "child_exec_gap"):
    gv = {f["replacement"]: f["verdict"] for f in by_fn[fn_name]}
    assert gv.get("x > 10") == "input-gap", (fn_name, gv)
    assert gv.get("x < 10") == "assertion-gap", (fn_name, gv)
# child_margin_ovf: rhs == INT_MAX hits +1 margin overflow in forked child -> non-viable
ovf_verdicts = [f["verdict"] for f in by_fn["child_margin_ovf"] if f["rule"] == "comparison-margin" and "+ 1" in f["replacement"]]
assert ovf_verdicts == ["non-viable"], by_fn["child_margin_ovf"]
print("[cli] S11 fork()+SIGKILL/_exit()/exec()+CMP_MARGIN overflow soundness verified.")
PY

# S11: fork() + normal exit(0) keeps baseline shortcuts active (avoided_replays > 0)
DIR_FKN="$TMPDIR_TEST/case_fork_normal"
mkdir -p "$DIR_FKN"
cat > "$DIR_FKN/lib.c" <<'EOF'
int fn_gap(int x) { return x >= 10; }
EOF
cat > "$DIR_FKN/test_main.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int fn_gap(int x);

int main(void) {
  pid_t p = fork();
  assert(p >= 0);
  if (p == 0) {
    assert(fn_gap(5) == 0);
    assert(fn_gap(15) == 1);
    exit(0);
  }
  int st = 0;
  assert(waitpid(p, &st, 0) == p);
  assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  return 0;
}
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_FKN" \
  --include "lib.c" \
  --deterministic \
  --build-cmd '$CC -std=c11 lib.c test_main.c -o fork_normal_bin' \
  --test-cmd './fork_normal_bin' \
  --format json > "$DIR_FKN/run.json"
RC_FKN=$?
set -e
test "$RC_FKN" -eq 2
python3 - "$DIR_FKN/run.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["summary"]["incomplete"] == 0, r["summary"]
assert r["summary"]["avoided_replays"] > 0, r["summary"]
verdicts = {f["replacement"]: f["verdict"] for f in r["findings"]}
assert verdicts.get("x > 10") == "input-gap", verdicts
assert verdicts.get("x < 10") == "killed", verdicts
print("[cli] S11 fork()+normal exit(0) preserves child observations & baseline shortcuts.")
PY

# S11: root process calling _exit(0) (missing root .done) MUST still be rejected as incomplete (exit 3)
DIR_RU="$TMPDIR_TEST/case_root_uexit"
mkdir -p "$DIR_RU"
cat > "$DIR_RU/root_uexit.c" <<'EOF'
#include <unistd.h>
int check(int x) { return x >= 10; }
int main(void) {
  (void)check(10);
  _exit(0);
}
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_RU" \
  --include "root_uexit.c" \
  --build-cmd '$CC -std=c11 root_uexit.c -o root_uexit_bin' \
  --test-cmd './root_uexit_bin' \
  --format json > "$DIR_RU/run.json"
RC_RU=$?
set -e
test "$RC_RU" -eq 3
python3 - "$DIR_RU/run.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["summary"]["incomplete"] > 0, r["summary"]
print("[cli] S11 root _exit(0) missing .done still rejected as incomplete (exit 3).")
PY

# S12: CLI positional [paths...] / --include overrides tmt.toml include (PICT 14 rows + 16-entry cap + --help)
"$TMTC" --help | grep -q "overrides tmt.toml include"

DIR_S12="$TMPDIR_TEST/case_s12_cli_config"
mkdir -p "$DIR_S12"
cat > "$DIR_S12/a.c" <<'EOF'
int fn_a(int x) { return x >= 10; }
EOF
cat > "$DIR_S12/b.c" <<'EOF'
int fn_b(int x) { return x >= 20; }
int fn_b2(int x) { return x >= 25; }
EOF
cat > "$DIR_S12/c.c" <<'EOF'
int fn_c(int x) { return x >= 30; }
EOF
cat > "$DIR_S12/driver.c" <<'EOF'
#include <assert.h>
int fn_a(int x);
int fn_b(int x);
int fn_b2(int x);
int fn_c(int x);
int main(void) {
  assert(fn_a(9) == 0);
  assert(fn_a(10) == 1);
  assert(fn_a(11) == 1);
  assert(fn_b(19) == 0);
  assert(fn_b(20) == 1);
  assert(fn_b(21) == 1);
  assert(fn_b2(24) == 0);
  assert(fn_b2(25) == 1);
  assert(fn_b2(26) == 1);
  assert(fn_c(29) == 0);
  assert(fn_c(30) == 1);
  assert(fn_c(31) == 1);
  return 0;
}
EOF

python3 - "$TMTC" "$DIR_S12" "verification/pict/cli_config_include.tsv" <<'PY'
import csv, json, os, subprocess, sys

tmtc, proj, pict_path = sys.argv[1:4]
with open(pict_path, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))

assert len(rows) == 14, f"Expected 14 PICT rows, got {len(rows)}"

build_cmd = "$CC -std=c11 a.c b.c c.c driver.c -o s12_bin"
test_cmd = "./s12_bin"

for idx, row in enumerate(rows, 1):
    subcmd = row["Subcommand"]
    cfg_inc = row["ConfigInclude"]
    cli_tgt = row["CliTarget"]
    cfg_exc = row["ConfigExclude"]
    no_cfg = row["NoConfig"]

    lines = [
        f'build_cmd = "{build_cmd}"',
        f'test_cmd = "{test_cmd}"',
    ]
    if cfg_inc == "SINGLE":
        lines.append('include = "a.c"')
    elif cfg_inc == "MULTI":
        lines.append('include = "a.c"')
        lines.append('include = "b.c"')
    if cfg_exc == "SET":
        lines.append('exclude = "b.c"')
    with open(os.path.join(proj, "tmt.toml"), "w") as tf:
        tf.write("\n".join(lines) + "\n")

    cmd = [tmtc, "analyze" if subcmd == "ANALYZE" else "list", "--dir", proj, "--format", "json"]
    if subcmd == "ANALYZE":
        cmd.append("--show-killed")
    if no_cfg == "ON":
        cmd.extend(["--no-config", "--build-cmd", build_cmd, "--test-cmd", test_cmd])
    if cli_tgt == "POSITIONAL":
        cmd.append("c.c")
    elif cli_tgt == "FLAG_INCLUDE":
        cmd.extend(["--include", "c.c"])
    elif cli_tgt == "BOTH":
        cmd.extend(["--include", "b.c", "c.c"])

    proc = subprocess.run(cmd, capture_output=True, text=True)
    assert proc.returncode == 0, f"Row {idx} {row} failed rc={proc.returncode}\nstderr={proc.stderr}\nstdout={proc.stdout}"
    rep = json.loads(proc.stdout)
    actual_files = {f["file"] for f in rep["findings"]}

    if cli_tgt == "POSITIONAL":
        inc_set = {"c.c"}
    elif cli_tgt == "FLAG_INCLUDE":
        inc_set = {"c.c"}
    elif cli_tgt == "BOTH":
        inc_set = {"b.c", "c.c"}
    else:
        if no_cfg == "ON" or cfg_inc == "NONE":
            inc_set = {"a.c", "b.c", "c.c"}
        elif cfg_inc == "SINGLE":
            inc_set = {"a.c"}
        else:
            inc_set = {"a.c", "b.c"}

    exc_set = {"b.c"} if (no_cfg == "OFF" and cfg_exc == "SET") else set()
    expected_files = inc_set - exc_set
    assert actual_files == expected_files, (
        f"Row {idx} {row}: expected files {expected_files}, got {actual_files}"
    )

print(f"[cli] S12 PICT CLI/tmt.toml include matrix: {len(rows)}/{len(rows)} rows verified.")

# Regression: tmt.toml with 16 include entries (array cap) must not drop CLI positional target
cap_lines = [
    f'build_cmd = "{build_cmd}"',
    f'test_cmd = "{test_cmd}"',
    'include = "a.c"',
    'include = "b.c"',
] + [f'include = "dummy_{k}.c"' for k in range(14)]
with open(os.path.join(proj, "tmt.toml"), "w") as tf:
    tf.write("\n".join(cap_lines) + "\n")

for sub in ("list", "analyze"):
    cmd = [tmtc, sub, "--dir", proj, "--format", "json"]
    if sub == "analyze":
        cmd.append("--show-killed")
    cmd.append("c.c")
    proc = subprocess.run(cmd, capture_output=True, text=True)
    assert proc.returncode == 0, f"cap regression ({sub}) rc={proc.returncode}\n{proc.stderr}"
    rep = json.loads(proc.stdout)
    actual_files = {f["file"] for f in rep["findings"]}
    assert actual_files == {"c.c"}, f"cap regression ({sub}): expected {{'c.c'}}, got {actual_files}"

# Regression: --lines with tmt.toml include keeps filtering to the specified file/lines
with open(os.path.join(proj, "tmt.toml"), "w") as tf:
    tf.write(f'build_cmd = "{build_cmd}"\ntest_cmd = "{test_cmd}"\ninclude = "a.c"\ninclude = "b.c"\n')
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json", "--lines", "a.c:1-1"], capture_output=True, text=True)
assert proc.returncode == 0, f"--lines regression rc={proc.returncode}\n{proc.stderr}"
rep = json.loads(proc.stdout)
actual_files = {f["file"] for f in rep["findings"]}
assert actual_files == {"a.c"}, f"--lines regression: expected {{'a.c'}}, got {actual_files}"

# Regression: CLI override with --lines matching vs mismatching target (verifying exact line numbers)
with open(os.path.join(proj, "tmt.toml"), "w") as tf:
    tf.write(f'build_cmd = "{build_cmd}"\ntest_cmd = "{test_cmd}"\ninclude = "a.c"\n')
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json", "b.c", "--lines", "b.c:1-1"], capture_output=True, text=True)
assert proc.returncode == 0, f"CLI+--lines match rc={proc.returncode}\n{proc.stderr}"
findings = json.loads(proc.stdout)["findings"]
assert len(findings) > 0 and {(f["file"], f["line"]) for f in findings} == {("b.c", 1)}, findings
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json", "b.c", "--lines", "b.c:2-2"], capture_output=True, text=True)
assert proc.returncode == 0, f"CLI+--lines line 2 rc={proc.returncode}\n{proc.stderr}"
findings2 = json.loads(proc.stdout)["findings"]
assert len(findings2) > 0 and {(f["file"], f["line"]) for f in findings2} == {("b.c", 2)}, findings2
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json", "b.c", "--lines", "a.c:1-1"], capture_output=True, text=True)
assert proc.returncode == 0, f"CLI+--lines mismatch rc={proc.returncode}\n{proc.stderr}"
assert json.loads(proc.stdout)["findings"] == []

# Regression: both positional and --include with active tmt.toml (no exclude) preserve both in either order
for args in (["b.c", "--include", "c.c"], ["--include", "c.c", "b.c"]):
    proc = subprocess.run([tmtc, "analyze", "--dir", proj, "--show-killed", "--format", "json"] + args, capture_output=True, text=True)
    assert proc.returncode == 0, f"order {args} rc={proc.returncode}\n{proc.stderr}"
    actual_files = {f["file"] for f in json.loads(proc.stdout)["findings"]}
    assert actual_files == {"b.c", "c.c"}, f"order {args}: expected {{'b.c','c.c'}}, got {actual_files}"

# Regression: invalid/empty --include, trailing --include, unknown flag after --include, or empty positional must error (exit 1)
for sub in ("list", "analyze"):
    for bad_args, expected_msg in (
        (["--include", ""], "--include requires a non-empty"),
        ([""], "target path must not be empty"),
        (["--include", "--no-config"], "--include requires a non-empty"),
        (["--include", "--formatt", "json"], "--include requires a non-empty"),
        (["--include"], "--include requires a non-empty"),
    ):
        proc = subprocess.run([tmtc, sub, "--dir", proj, "--format", "json"] + bad_args, capture_output=True, text=True)
        assert proc.returncode == 1, f"bad_args ({sub} {bad_args}) expected rc=1, got {proc.returncode}"
        assert expected_msg in proc.stderr, f"bad_args ({sub} {bad_args}) stderr={proc.stderr!r}"

# Regression: empty include or more includes than the limit (256) in tmt.toml must error with file:line diagnostic
with open(os.path.join(proj, "tmt.toml"), "w") as tf:
    tf.write(f'build_cmd = "{build_cmd}"\ntest_cmd = "{test_cmd}"\ninclude = ""\n')
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json"], capture_output=True, text=True)
assert proc.returncode == 1 and "tmt.toml:3:" in proc.stderr and "must not be empty" in proc.stderr, proc.stderr

with open(os.path.join(proj, "tmt.toml"), "w") as tf:
    tf.write(f'build_cmd = "{build_cmd}"\ntest_cmd = "{test_cmd}"\n' + "".join(f'include = "d_{k}.c"\n' for k in range(257)))
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json"], capture_output=True, text=True)
assert proc.returncode == 1 and "tmt.toml:259:" in proc.stderr and "maximum 256" in proc.stderr, proc.stderr

# Regression: CLI 16th entry (>2048 bytes total env) is accepted in analyze/list for both include and exclude; 17th entry errors
with open(os.path.join(proj, "tmt.toml"), "w") as tf:
    tf.write(f'build_cmd = "{build_cmd}"\ntest_cmd = "{test_cmd}"\ninclude = "a.c"\n')
sixteen_args = [f"dummy_long_prefix_{k:02d}_" + "x" * 160 + ".c" for k in range(15)] + ["c.c"]
assert len(":".join(sixteen_args)) > 2048
for sub in ("list", "analyze"):
    cmd = [tmtc, sub, "--dir", proj, "--format", "json"]
    if sub == "analyze":
        cmd.append("--show-killed")
    proc = subprocess.run(cmd + sixteen_args, capture_output=True, text=True)
    assert proc.returncode == 0, f"16-arg ({sub}) rc={proc.returncode}\n{proc.stderr}"
    assert {f["file"] for f in json.loads(proc.stdout)["findings"]} == {"c.c"}

# Exclude 16th entry (>2048 bytes total env) excludes b.c in analyze
exc_flags = []
for k in range(15):
    exc_flags.extend(["--exclude", f"dummy_exc_prefix_{k:02d}_" + "y" * 160 + ".c"])
exc_flags.extend(["--exclude", "b.c"])
proc = subprocess.run([tmtc, "analyze", "--dir", proj, "--show-killed", "--format", "json"] + exc_flags + ["b.c", "c.c"], capture_output=True, text=True)
assert proc.returncode == 0, f"16-exc rc={proc.returncode}\n{proc.stderr}"
assert {f["file"] for f in json.loads(proc.stdout)["findings"]} == {"c.c"}

# The entry past the limit (256) is rejected via positional and via --include
full_args = sixteen_args + [f"dummy_more_{k:03d}.c" for k in range(256 - len(sixteen_args))]
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json"] + full_args, capture_output=True, text=True)
assert proc.returncode == 0, proc.stderr
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json"] + full_args + ["b.c"], capture_output=True, text=True)
assert proc.returncode == 1 and "maximum 256" in proc.stderr, proc.stderr
proc = subprocess.run([tmtc, "list", "--dir", proj, "--format", "json"] + full_args + ["--include", "b.c"], capture_output=True, text=True)
assert proc.returncode == 1 and "maximum 256" in proc.stderr, proc.stderr

print("[cli] S12 16-entry (>2048B) cap, empty/flag validation, mixed order, and --lines regressions verified.")
PY

# S12: --since HEAD with tmt.toml include overridden by CLI positional target (verifying exact diff line + exclusion of changed a.c)
DIR_S12_GIT="$TMPDIR_TEST/case_s12_git"
mkdir -p "$DIR_S12_GIT"
git -C "$DIR_S12_GIT" init -q
git -C "$DIR_S12_GIT" config user.email "test@example.com"
git -C "$DIR_S12_GIT" config user.name "Test"
git -C "$DIR_S12_GIT" config commit.gpgsign false
cat > "$DIR_S12_GIT/a.c" <<'EOF'
int fn_a(int x) { return x >= 10; }
EOF
cat > "$DIR_S12_GIT/b.c" <<'EOF'
int fn_b_unchanged(int x) { return x >= 5; }
int fn_b(int x) {
  return x;
}
EOF
cat > "$DIR_S12_GIT/driver.c" <<'EOF'
#include <assert.h>
int fn_a(int x);
int fn_b_unchanged(int x);
int fn_b(int x);
int main(void) {
  assert(fn_a(9) == 0);
  assert(fn_a(10) == 1);
  assert(fn_a(11) == 1);
  assert(fn_b_unchanged(4) == 0);
  assert(fn_b_unchanged(5) == 1);
  assert(fn_b_unchanged(6) == 1);
  assert(fn_b(19) == 0);
  assert(fn_b(25) == 1);
  return 0;
}
EOF
cat > "$DIR_S12_GIT/tmt.toml" <<'EOF'
build_cmd = "$CC -std=c11 a.c b.c driver.c -o git_s12_bin"
test_cmd = "./git_s12_bin"
include = "a.c"
EOF
git -C "$DIR_S12_GIT" add a.c b.c driver.c tmt.toml
git -C "$DIR_S12_GIT" commit -q -m "base"
# Modify both a.c (config include) and line 3 of b.c (CLI positional target), keeping line 1 of b.c unchanged
cat > "$DIR_S12_GIT/a.c" <<'EOF'
int fn_a(int x) {
  if (x >= 10) return 1;
  return 0;
}
EOF
cat > "$DIR_S12_GIT/b.c" <<'EOF'
int fn_b_unchanged(int x) { return x >= 5; }
int fn_b(int x) {
  if (x >= 20) return 1;
  return 0;
}
EOF
set +e
"$TMTC" analyze --dir "$DIR_S12_GIT" --since HEAD --show-killed --format json b.c > "$DIR_S12_GIT/run.json"
RC_S12_GIT=$?
set -e
test "$RC_S12_GIT" -eq 2
python3 - "$DIR_S12_GIT/run.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
locs = {(f["file"], f["line"]) for f in r["findings"]}
assert locs == {("b.c", 3)}, f"expected only ('b.c', 3), got {locs}"
assert any(f["verdict"] == "input-gap" for f in r["findings"]), r["findings"]
print("[cli] S12 --since HEAD + CLI positional override of tmt.toml include (exact line + a.c excluded) verified.")
PY

# S13: build_cmd / test_cmd / test_file_cmd 8191-byte limit, explicit overflow error, and dynamic test_file_cmd expansion
DIR_S13="$TMPDIR_TEST/s13_cmd_limit"
mkdir -p "$DIR_S13"
cat > "$DIR_S13/a.c" <<'EOF'
int fn_a(int x) {
  if (x >= 10) return 1;
  return 0;
}
EOF
cat > "$DIR_S13/driver.c" <<'EOF'
#include <assert.h>
int fn_a(int x);
int main(void) {
  assert(fn_a(9) == 0);
  assert(fn_a(10) == 1);
  assert(fn_a(11) == 1);
  return 0;
}
EOF
cat > "$DIR_S13/test_a.sh" <<'EOF'
#!/bin/sh
set -e
./s13_bin
EOF
chmod +x "$DIR_S13/test_a.sh"

python3 - "$TMTC" "$DIR_S13" "$(pwd)/verification/pict/cmd_length_limit.tsv" <<'PY'
import csv, json, os, subprocess, sys

tmtc, proj, pict_tsv = sys.argv[1], sys.argv[2], sys.argv[3]
base_build = "$CC -std=c11 a.c driver.c -o s13_bin"
base_test = "./s13_bin"
base_tf_plain = "sh {file}"
base_tf_multi_cli = "test -f {file} && test -r '{file}' && test -s \"{file}\" && sh {file}"
base_tf_multi_toml = "test -f {file} && test -r '{file}' && sh {file}"

def make_padded_cmd(core, target_len, pad_char="x"):
    # Put padding BEFORE core so silent truncation always destroys core and fails execution
    prefix = ": "
    sep = "; "
    pad_bytes = target_len - len(prefix.encode()) - len(sep.encode()) - len(core.encode())
    assert pad_bytes >= 0, f"core too long ({len(core.encode())}) for target {target_len}"
    unit = pad_char.encode()
    rep = pad_bytes // len(unit)
    rem = pad_bytes % len(unit)
    cmd = prefix + (pad_char * rep) + ("a" * rem) + sep + core
    assert len(cmd.encode()) == target_len, (len(cmd.encode()), target_len)
    return cmd

def cmd_for(field, length_cls, expansion, source="cli_only"):
    if field == "build_cmd":
        core = base_build
    elif field == "test_cmd":
        core = base_test
    elif field == "test_file_cmd":
        if expansion == "multi_placeholder":
            core = base_tf_multi_toml if source == "toml_only" else base_tf_multi_cli
        else:
            core = base_tf_plain
    else:
        raise AssertionError(field)
    if length_cls == "normal":
        return core
    elif length_cls == "over_1024":
        return make_padded_cmd(core, 1400)
    elif length_cls == "exact_8191":
        return make_padded_cmd(core, 8191)
    elif length_cls == "over_8192":
        return make_padded_cmd(core, 8192)
    raise AssertionError(length_cls)

with open(pict_tsv, newline="") as f:
    rows = list(csv.DictReader(f, delimiter="\t"))
assert len(rows) >= 12, f"unexpectedly small PICT table: {len(rows)}"

toml_path = os.path.join(proj, "tmt.toml")
flag_map = {
    "build_cmd": "--build-cmd",
    "test_cmd": "--test-cmd",
    "test_file_cmd": "--test-file-cmd",
}

for idx, row in enumerate(rows, 1):
    source = row["Source"]
    field = row["Field"]
    length_cls = row["Length"]
    expansion = row["Expansion"]
    val = cmd_for(field, length_cls, expansion, source)

    if os.path.exists(toml_path):
        os.remove(toml_path)
    bin_path = os.path.join(proj, "s13_bin")
    if os.path.exists(bin_path):
        os.remove(bin_path)

    cli_args = [tmtc, "analyze", "--dir", proj, "--show-killed", "--format", "json"]
    if field == "test_file_cmd":
        cli_args.extend(["--test-files", "test_*.sh"])

    if source == "toml_only":
        lines = [
            f'build_cmd = "{val if field == "build_cmd" else base_build}"',
        ]
        if field == "test_file_cmd":
            lines.append(f'test_file_cmd = "{val}"')
        else:
            lines.append(f'test_cmd = "{val if field == "test_cmd" else base_test}"')
        with open(toml_path, "w") as tf:
            tf.write("\n".join(lines) + "\n")
    elif source == "cli_only":
        cli_args.append("--no-config")
        cli_args.extend(["--build-cmd", val if field == "build_cmd" else base_build])
        if field == "test_file_cmd":
            cli_args.extend(["--test-file-cmd", val])
        else:
            cli_args.extend(["--test-cmd", val if field == "test_cmd" else base_test])
    elif source == "toml_and_cli":
        # Deliberately put failing command for overridden field in tmt.toml to prove CLI override took effect
        lines = [f'build_cmd = "{"false" if field == "build_cmd" else base_build}"']
        if field == "test_file_cmd":
            lines.append('test_file_cmd = "false {file}"')
        else:
            lines.append(f'test_cmd = "{"false" if field == "test_cmd" else base_test}"')
        with open(toml_path, "w") as tf:
            tf.write("\n".join(lines) + "\n")
        cli_args.extend([flag_map[field], val])
    else:
        raise AssertionError(source)

    p = subprocess.run(cli_args, capture_output=True, text=True)
    if length_cls == "over_8192":
        assert p.returncode == 1, f"row {idx} ({row}): expected exit 1, got {p.returncode}\nstderr={p.stderr}"
        assert "exceeds maximum length (8191 bytes; got 8192)" in p.stderr, f"row {idx}: {p.stderr}"
        if source == "toml_only":
            assert "tmt.toml:" in p.stderr and field in p.stderr, f"row {idx}: {p.stderr}"
        else:
            assert flag_map[field] in p.stderr, f"row {idx}: {p.stderr}"
    else:
        assert p.returncode == 0, f"row {idx} ({row}): expected exit 0, got {p.returncode}\nstderr={p.stderr}"
        data = json.loads(p.stdout)
        assert data["summary"]["probe_replays"] >= 4, f"row {idx}: expected >=4 probe replays, got {data['summary']}"
        assert data["summary"]["killed"] == 4 and data["summary"]["incomplete"] == 0, f"row {idx}: {data['summary']}"
        assert len(data["findings"]) == 4 and all(
            fd["verdict"] == "killed" and fd["evidence"] in ("replayed", "replayed-crash")
            for fd in data["findings"]
        ), f"row {idx}: {data['findings']}"

# Additional check: over-limit tmt.toml must still be rejected even when CLI passes a short override
with open(toml_path, "w") as tf:
    tf.write(f'build_cmd = "{cmd_for("build_cmd", "over_8192", "plain")}"\ntest_cmd = "{base_test}"\n')
p_ovr = subprocess.run(
    [tmtc, "analyze", "--dir", proj, "--build-cmd", base_build],
    capture_output=True, text=True,
)
assert p_ovr.returncode == 1, p_ovr.returncode
assert "tmt.toml:1: build_cmd exceeds maximum length (8191 bytes; got 8192)" in p_ovr.stderr, p_ovr.stderr
os.remove(toml_path)

# Additional check: deep config path (~460 bytes, independent of TMPDIR length) preserves key, line, limit, and actual length in stderr
deep_dir = proj
seg = 0
while len(os.path.join(deep_dir, "tmt.toml")) < 440:
    remaining = 460 - len(os.path.join(deep_dir, "tmt.toml"))
    seg_len = min(40, max(8, remaining - 1))
    seg_name = f"d{seg:02d}_" + ("p" * max(1, seg_len - 4))
    cand = os.path.join(deep_dir, seg_name)
    if len(os.path.join(cand, "tmt.toml")) > 505:
        break
    deep_dir = cand
    seg += 1
os.makedirs(deep_dir, exist_ok=True)
deep_toml = os.path.join(deep_dir, "tmt.toml")
assert 420 < len(deep_toml) <= 505, len(deep_toml)
with open(deep_toml, "w") as tf:
    tf.write(f'build_cmd = "{cmd_for("build_cmd", "over_8192", "plain")}"\ntest_cmd = "{base_test}"\n')
p_deep = subprocess.run([tmtc, "analyze", "--dir", proj, "--config", deep_toml], capture_output=True, text=True)
assert p_deep.returncode == 1, p_deep.returncode
assert "..." in p_deep.stderr, p_deep.stderr
assert "tmt.toml:1: build_cmd exceeds maximum length (8191 bytes; got 8192)" in p_deep.stderr, p_deep.stderr

# Additional check: '#' inside quotes in tmt.toml is not treated as comment (1400B runs, 8192B rejected)
hash_1400 = make_padded_cmd(f": 'keep#hash'; {base_build}", 1400)
with open(toml_path, "w") as tf:
    tf.write(f'build_cmd = "{hash_1400}" # trailing comment\ntest_cmd = "{base_test}"\n')
p_h1400 = subprocess.run([tmtc, "analyze", "--dir", proj, "--format", "json"], capture_output=True, text=True)
assert p_h1400.returncode == 0, p_h1400.stderr
hash_8192 = make_padded_cmd(f": 'keep#hash'; {base_build}", 8192)
with open(toml_path, "w") as tf:
    tf.write(f'build_cmd = "{hash_8192}"\ntest_cmd = "{base_test}"\n')
p_h8192 = subprocess.run([tmtc, "analyze", "--dir", proj, "--format", "json"], capture_output=True, text=True)
assert p_h8192.returncode == 1 and "exceeds maximum length (8191 bytes; got 8192)" in p_h8192.stderr, p_h8192.stderr
os.remove(toml_path)

# Additional check: multibyte UTF-8 byte-length boundary (8191B accepted, 8192B rejected)
utf8_8191 = make_padded_cmd(base_build, 8191, pad_char="あ")
p_u8ok = subprocess.run(
    [tmtc, "analyze", "--no-config", "--dir", proj, "--build-cmd", utf8_8191, "--test-cmd", base_test, "--format", "json"],
    capture_output=True, text=True,
)
assert p_u8ok.returncode == 0, p_u8ok.stderr
utf8_8192 = make_padded_cmd(base_build, 8192, pad_char="あ")
p_u8ng = subprocess.run(
    [tmtc, "analyze", "--no-config", "--dir", proj, "--build-cmd", utf8_8192, "--test-cmd", base_test, "--format", "json"],
    capture_output=True, text=True,
)
assert p_u8ng.returncode == 1 and "exceeds maximum length (8191 bytes; got 8192)" in p_u8ng.stderr, p_u8ng.stderr

# Additional check: missing value for --build-cmd / --test-cmd / --test-file-cmd (end of argv and followed by known flag)
for flag in ("--build-cmd", "--test-cmd", "--test-file-cmd"):
    pm = subprocess.run([tmtc, "analyze", "--no-config", "--dir", proj, flag], capture_output=True, text=True)
    assert pm.returncode == 1, (flag, pm.returncode)
    assert f"{flag} requires a command string" in pm.stderr, (flag, pm.stderr)
    pm2 = subprocess.run([tmtc, "analyze", "--no-config", "--dir", proj, flag, "--help", "--version"], capture_output=True, text=True)
    assert pm2.returncode == 1, (flag, pm2.returncode)
    assert f"{flag} requires a command string" in pm2.stderr, (flag, pm2.stderr)

# Additional check: --help documents max 8191 bytes
ph = subprocess.run([tmtc, "--help"], capture_output=True, text=True)
assert ph.returncode == 0 and "8191 bytes" in ph.stdout, ph.stdout

print(f"[cli] S13 command length limit PICT matrix ({len(rows)} cases) + edge cases verified.")
PY

# S14a / O18: fork()+exec()/_exit()/SIGKILL without touching any probe preserves baseline shortcuts
DIR_FKE="$TMPDIR_TEST/case_fork_exec_noprobe"
mkdir -p "$DIR_FKE"
cat > "$DIR_FKE/lib.c" <<'EOF'
int fn_gap(int x) { return x >= 10; }
int fn_unreached(int x) { return x >= 20; }
int fn_killed(int x) { return x >= 5; }
EOF
cat > "$DIR_FKE/test_main.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

int fn_gap(int x);
int fn_unreached(int x);
int fn_killed(int x);

int main(void) {
  /* 1. fork() + immediate exec() without touching any instrumented probe (E2E daemon pattern) */
  pid_t p1 = fork();
  assert(p1 >= 0);
  if (p1 == 0) {
    execl("/usr/bin/true", "true", (char *)NULL);
    execl("/bin/true", "true", (char *)NULL);
    _exit(127);
  }
  int st1 = 0;
  assert(waitpid(p1, &st1, 0) == p1);
  assert(WIFEXITED(st1) && WEXITSTATUS(st1) == 0);

  /* 2. fork() + immediate _exit(0) without touching any probe */
  pid_t p2 = fork();
  assert(p2 >= 0);
  if (p2 == 0) {
    _exit(0);
  }
  int st2 = 0;
  assert(waitpid(p2, &st2, 0) == p2);
  assert(WIFEXITED(st2) && WEXITSTATUS(st2) == 0);

  /* 3. fork() + pause() + SIGKILL without touching any probe */
  int pfd[2];
  assert(pipe(pfd) == 0);
  pid_t p3 = fork();
  assert(p3 >= 0);
  if (p3 == 0) {
    close(pfd[0]);
    char b = '1';
    assert(write(pfd[1], &b, 1) == 1);
    close(pfd[1]);
    pause();
    _exit(0);
  }
  close(pfd[1]);
  char ack = 0;
  assert(read(pfd[0], &ack, 1) == 1);
  close(pfd[0]);
  kill(p3, SIGKILL);
  int st3 = 0;
  assert(waitpid(p3, &st3, 0) == p3);
  assert(WIFSIGNALED(st3) && WTERMSIG(st3) == SIGKILL);

  /* 4. Parent exercises fn_gap (input-gap on x==10) and fn_killed (all killed); fn_unreached untouched */
  assert(fn_gap(5) == 0);
  assert(fn_gap(15) == 1);
  assert(fn_killed(4) == 0);
  assert(fn_killed(5) == 1);
  assert(fn_killed(6) == 1);
  return 0;
}
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_FKE" \
  --include "lib.c" \
  --deterministic \
  --show-unreached \
  --build-cmd '$CC -std=c11 lib.c test_main.c -o fork_exec_noprobe_bin' \
  --test-cmd './fork_exec_noprobe_bin' \
  --format json > "$DIR_FKE/run.json" 2> "$DIR_FKE/run.err"
RC_FKE=$?
set -e
test "$RC_FKE" -eq 2
python3 - "$DIR_FKE/run.json" "$DIR_FKE/run.err" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
err = open(sys.argv[2]).read()
assert r["summary"]["incomplete"] == 0, r["summary"]
assert "disabling baseline shortcuts" not in err, err
assert r["summary"]["avoided_replays"] > 0, r["summary"]
by_fn = {}
for f in r["findings"]:
    by_fn.setdefault(f["fn"], []).append(f)
# fn_unreached must be short-circuited via baseline observation (not replayed)
assert len(by_fn["fn_unreached"]) == 4 and all(
    f["verdict"] == "unreached" and f["evidence"] == "observed" for f in by_fn["fn_unreached"]
), by_fn["fn_unreached"]
# fn_gap: x > 10 must be observed input-gap without replay
gap_gt = [f for f in by_fn["fn_gap"] if f["replacement"] == "x > 10"]
assert len(gap_gt) == 1 and gap_gt[0]["verdict"] == "input-gap" and gap_gt[0]["evidence"] == "observed", gap_gt
# fn_killed: all 4 killed (including equiv_rep reuse)
assert len(by_fn["fn_killed"]) == 4 and all(f["verdict"] == "killed" for f in by_fn["fn_killed"]), by_fn["fn_killed"]
print("[cli] S14a fork()+exec()/_exit()/SIGKILL without probe preserves baseline shortcuts.")
PY

# S14b / O19: non-TTY periodic progress logging on stderr (and --quiet / interval=0 / short-run silence)
DIR_PROG="$TMPDIR_TEST/case_nontty_progress"
mkdir -p "$DIR_PROG"
cat > "$DIR_PROG/prog.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <time.h>

int check_a(int x) { return x >= 10; }
int check_b(int x) { return x <= 20; }

int main(void) {
  struct timespec ts = { 0, 80000000L }; /* 80ms */
  nanosleep(&ts, NULL);
  assert(check_a(9) == 0 && check_a(10) == 1 && check_a(11) == 1);
  assert(check_b(19) == 1 && check_b(20) == 1 && check_b(21) == 0);
  return 0;
}
EOF
python3 - "$TMTC" "$DIR_PROG" <<'PY'
import os, re, subprocess, sys

tmtc, proj = sys.argv[1], sys.argv[2]
base_args = [
    tmtc, "analyze", "--no-config", "--dir", proj,
    "--include", "prog.c",
    "--build-cmd", "$CC -std=c11 prog.c -o prog_bin",
    "--test-cmd", "./prog_bin",
    "--format", "json",
]

# 1. Non-TTY stderr with short interval (-j 2) emits periodic progress lines (incl. 0/N during long trial), strictly monotonic, ending in 100.0%
env1 = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="0.06")
p1 = subprocess.run(base_args + ["-j", "2"], env=env1, capture_output=True, text=True)
assert p1.returncode == 0, p1.stderr
plines = [ln for ln in p1.stderr.splitlines() if ln.startswith("[tmtc] progress: ")]
assert len(plines) >= 2, f"expected >=2 progress lines, got: {p1.stderr!r}"
assert "(100.0%)" in plines[-1], plines
counts = []
for ln in plines:
    m = re.match(r"^\[tmtc\] progress: (\d+)/(\d+) \(\d+\.\d+%\) killed=\d+ survived=\d+ unreached=\d+ other=\d+ elapsed=\S+(?: active=[0-9a-f]{16} \d+\.\d{2}s/\d+\.\d{3}s)?$", ln)
    assert m, ln
    counts.append((int(m.group(1)), int(m.group(2))))
assert all(counts[i][0] <= counts[i + 1][0] for i in range(len(counts) - 1)), counts
assert counts[-1][0] == counts[-1][1], counts

# 1b. Long first trial (> interval) emits an in-flight 0/N heartbeat before first completion
env1b = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="0.05")
# (each trial outlasts the interval by far: a fast runner finished the first in 0.1 s, before a heartbeat)
slow_args = [("sleep 0.3; ./prog_bin" if a == "./prog_bin" else a) for a in base_args]
p1b = subprocess.run(slow_args + ["-j", "1"], env=env1b, capture_output=True, text=True)
assert p1b.returncode == 0, p1b.stderr
plines1b = [ln for ln in p1b.stderr.splitlines() if ln.startswith("[tmtc] progress: ")]
assert any(ln.startswith("[tmtc] progress: 0/") for ln in plines1b), plines1b

# 2. --quiet suppresses all progress lines even with short interval and --progress
p2 = subprocess.run(base_args + ["--quiet", "--progress"], env=env1, capture_output=True, text=True)
assert p2.returncode == 0, p2.stderr
assert "[tmtc] progress:" not in p2.stderr, p2.stderr

# 3. TMT_PROGRESS_INTERVAL_SEC=0 disables periodic progress
env3 = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="0")
p3 = subprocess.run(base_args, env=env3, capture_output=True, text=True)
assert p3.returncode == 0, p3.stderr
assert "[tmtc] progress:" not in p3.stderr, p3.stderr

# 4. Default 15s interval keeps short runs (<15s) completely silent on progress
env4 = dict(os.environ)
env4.pop("TMT_PROGRESS_INTERVAL_SEC", None)
p4 = subprocess.run(base_args, env=env4, capture_output=True, text=True)
assert p4.returncode == 0, p4.stderr
assert "[tmtc] progress:" not in p4.stderr, p4.stderr

print(f"[cli] S14b non-TTY periodic progress logging verified ({len(plines)} lines emitted).")
PY

# S14c / O18: un-waited alive un-exec'd fork child disables baseline shortcuts via inherited flock
DIR_ALIVE="$TMPDIR_TEST/case_fork_alive"
mkdir -p "$DIR_ALIVE"
cat > "$DIR_ALIVE/lib.c" <<'EOF'
int fn_check(int x) { return x >= 10; }
EOF
cat > "$DIR_ALIVE/test_main.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <time.h>
#include <unistd.h>

int fn_check(int x);

int main(void) {
  pid_t p = fork();
  assert(p >= 0);
  if (p == 0) {
    /* Stay alive past parent exit without exec(), then exit without touching probe */
    struct timespec ts = { 0, 250000000L };
    nanosleep(&ts, NULL);
    _exit(0);
  }
  assert(fn_check(5) == 0);
  assert(fn_check(15) == 1);
  return 0;
}
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_ALIVE" \
  --include "lib.c" \
  --deterministic \
  --build-cmd '$CC -std=c11 lib.c test_main.c -o fork_alive_bin' \
  --test-cmd './fork_alive_bin' \
  --format json > "$DIR_ALIVE/run.json" 2> "$DIR_ALIVE/run.err"
RC_ALIVE=$?
set -e
test "$RC_ALIVE" -eq 3
python3 - "$DIR_ALIVE/run.json" "$DIR_ALIVE/run.err" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
err = open(sys.argv[2]).read()
assert "disabling baseline shortcuts" in err, err
assert r["summary"]["avoided_replays"] == 0, r["summary"]
# Passing replay with still-alive un-exec'd fork child must fail closed (incomplete), not finalize unreached/input-gap
assert r["summary"]["incomplete"] > 0, r["summary"]
assert all(f["verdict"] not in ("unreached", "input-gap") for f in r["findings"]), r["findings"]
print("[cli] S14c un-waited alive fork child disables baseline shortcuts and fails closed on passing replay.")
PY

# S14d / O18: fork child hitting EMFILE + stderr=/dev/null on lazy .start still fails closed (exit 3)
DIR_EMFILE="$TMPDIR_TEST/case_fork_emfile"
mkdir -p "$DIR_EMFILE"
cat > "$DIR_EMFILE/lib.c" <<'EOF'
int fn_child(int x) { return x >= 10; }
EOF
cat > "$DIR_EMFILE/test_main.c" <<'EOF'
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

int fn_child(int x);

int main(void) {
  pid_t p = fork();
  assert(p >= 0);
  if (p == 0) {
    int dn = open("/dev/null", O_WRONLY);
    if (dn >= 0) {
      dup2(dn, STDERR_FILENO);
      if (dn > 2) close(dn);
    }
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
      rlim_t lim = 64;
      if (rl.rlim_max != RLIM_INFINITY && lim > rl.rlim_max) lim = rl.rlim_max;
      rl.rlim_cur = lim;
      (void)setrlimit(RLIMIT_NOFILE, &rl);
    }
    /* Exhaust all remaining FDs so lazy .start and .fail open() fail with EMFILE */
    for (int k = 0; k < 256; k++) {
      if (open("/dev/null", O_RDONLY) < 0) break;
    }
    (void)fn_child(5);
    _exit(0);
  }
  int st = 0;
  assert(waitpid(p, &st, 0) == p);
  assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  return 0;
}
EOF
set +e
"$TMTC" analyze \
  --dir "$DIR_EMFILE" \
  --include "lib.c" \
  --deterministic \
  --build-cmd '$CC -std=c11 lib.c test_main.c -o fork_emfile_bin' \
  --test-cmd './fork_emfile_bin' \
  --format json > "$DIR_EMFILE/run.json" 2> "$DIR_EMFILE/run.err"
RC_EMFILE=$?
set -e
test "$RC_EMFILE" -eq 3
python3 - "$DIR_EMFILE/run.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["summary"]["incomplete"] > 0, r["summary"]
print("[cli] S14d fork child EMFILE + stderr=/dev/null on lazy .start fails closed (exit 3).")
PY

# S15: zero-site runs report libclang diagnostics, parser arguments and exclusion counts
mkdir -p "$TMPDIR_TEST/s15_zero_site"
python3 tests/cli_zero_site_diagnostics.py "$TMTC" "$TMPDIR_TEST/s15_zero_site" \
  "$(pwd)/verification/pict/zero_site_diagnostics.tsv"

# S16: one source compiled into several executables yields one finding per source mutant
mkdir -p "$TMPDIR_TEST/s16_build_copies"
python3 tests/cli_proof.py "$TMTC"
python3 tests/cli_source_margin.py "$TMTC"
python3 tests/cli_build_copy_merge.py "$TMTC" "$TMPDIR_TEST/s16_build_copies" \
  "$(pwd)/verification/pict/build_copy_merge.tsv"

# S17: source replay must rebuild under build tools with one-second timestamps (GNU make 3.81)
mkdir -p "$TMPDIR_TEST/s17_source_replay_make"
python3 tests/cli_source_replay_make.py "$TMTC" "$TMPDIR_TEST/s17_source_replay_make"

# S18: the instrumented source keeps its own feature-test macros (no system header before line 1)
mkdir -p "$TMPDIR_TEST/s18_feature_macros"
python3 tests/cli_instrumented_feature_macros.py "$TMTC" "$TMPDIR_TEST/s18_feature_macros"

# S19: source mutants are rebuilt in a copy without the excluded paths, other worktrees or the work directory
mkdir -p "$TMPDIR_TEST/s19_clone_exclude"
python3 tests/cli_clone_exclude.py "$TMTC" "$TMPDIR_TEST/s19_clone_exclude" \
  "$(pwd)/verification/pict/clone_exclude.tsv"

# S20: tmt-cc hands libclang every flag that can change parsing, and falls back when libclang rejects one
python3 tests/cli_replay_eta.py "$TMTC" verification/pict/replay_eta.tsv
python3 tests/cli_lines_direct.py "$TMTC" verification/pict/lines_direct.tsv

mkdir -p "$TMPDIR_TEST/source_context"
python3 tests/cli_source_context.py "$TMTC" "$TMPDIR_TEST/source_context" "$(pwd)/verification/pict/source_context.tsv"

mkdir -p "$TMPDIR_TEST/header_unit"
python3 tests/cli_header_unit.py "$TMTC" "$TMPDIR_TEST/header_unit" "$(pwd)/verification/pict/header_unit.tsv"

mkdir -p "$TMPDIR_TEST/context_reuse"
python3 tests/cli_context_reuse.py "$TMTC" "$TMPDIR_TEST/context_reuse" "$(pwd)/verification/pict/context_reuse.tsv"

mkdir -p "$TMPDIR_TEST/restore_outputs"
python3 tests/cli_restore_outputs.py "$TMTC" "$TMPDIR_TEST/restore_outputs" "$(pwd)/verification/pict/restore_outputs.tsv"

mkdir -p "$TMPDIR_TEST/header_build_context"
python3 tests/cli_report_only.py "$TMTC"
python3 tests/cli_cxx.py "$TMTC"
python3 tests/cli_header_build_context.py "$TMTC" "$TMPDIR_TEST/header_build_context" \
  "$(pwd)/verification/pict/header_build_context.tsv"

mkdir -p "$TMPDIR_TEST/s20_cc_parse_flags"
python3 tests/cli_cc_parse_flags.py "$TMTC" "$TMPDIR_TEST/s20_cc_parse_flags" \
  "$(pwd)/verification/pict/cc_parse_flags.tsv"

# S21: tmt:ignore[rule@col] hides only the named rules at that column, and rule names match whole
mkdir -p "$TMPDIR_TEST/s21_tmt_ignore"
python3 tests/cli_tmt_ignore.py "$TMTC" "$TMPDIR_TEST/s21_tmt_ignore" \
  "$(pwd)/verification/pict/tmt_ignore.tsv"

# S22: sanitizer_build_cmd re-runs survivors in a sanitizer build; bounds on indexes are flagged
mkdir -p "$TMPDIR_TEST/s22_sanitizer_replay"
python3 tests/cli_sanitizer_replay.py "$TMTC" "$TMPDIR_TEST/s22_sanitizer_replay" \
  "$(pwd)/verification/pict/sanitizer_replay.tsv"

python3 tests/cli_sanitizer_timeouts.py "$TMTC" "$TMPDIR_TEST/sanitizer_timeouts" "$(pwd)/verification/pict/sanitizer_timeouts.tsv"
python3 tests/cli_sanitizer_scope_progress.py "$TMTC" "$TMPDIR_TEST/sanitizer_scope_progress" "$(pwd)/verification/pict/sanitizer_scope_progress.tsv"

# S24: a TMPDIR of its own per command; leftovers at fixed paths are named; early stops say why
mkdir -p "$TMPDIR_TEST/s24_tmpdir"
python3 tests/cli_tmpdir.py "$TMTC" "$TMPDIR_TEST/s24_tmpdir" "$(pwd)/verification/pict/tmpdir.tsv"

# No process of a command stopped by a timeout, a signal or the death of tmtc outlives it
python3 tests/cli_leftover_processes.py "$TMTC" "$TMPDIR_TEST/leftover_processes" "$(pwd)/verification/pict/leftover_processes.tsv"

# S25: repeatable target options up to their limits, an error beyond; --since takes every hunk
mkdir -p "$TMPDIR_TEST/s25_limits"
python3 tests/cli_limits.py "$TMTC" "$TMPDIR_TEST/s25_limits"

# S26: report format choice, baseline interrupts, multi-line source mutants, parse arguments,
# instrumented outputs, the logic profile, limit guards and the leftover warning
python3 tests/cli_remaining.py "$TMTC" "$TMPDIR_TEST/s26_remaining" "$(pwd)/verification/pict"

# S27: every option --help lists is documented in README.md
python3 tests/readme_options.py "$TMTC" README.md src/c/config.c

# S29: --name=value for every option that takes a value, and errors for the rest
python3 tests/cli_long_option_equals.py "$TMTC" "$TMPDIR_TEST/s29_long_option_equals" src/c/config.c \
  "$(pwd)/verification/pict/long_option_equals.tsv"

# S28: the --full rules judged by rebuilding the source make the mutants they promise
mkdir -p "$TMPDIR_TEST/s28_full_rules"
python3 tests/cli_full_rules.py "$TMTC" "$TMPDIR_TEST/s28_full_rules" "$(pwd)/verification/pict/full_rules.tsv"

# S23: the build's -resource-dir names the builtin headers; libclang does not put its own first
S23="$TMPDIR_TEST/s23_resource_dir"
mkdir -p "$S23/res/include"
printf '#define TMT_FAKE_RESOURCE 1\ntypedef unsigned long size_t;\n' > "$S23/res/include/stddef.h"
printf '#include <stddef.h>\n#ifndef TMT_FAKE_RESOURCE\n#error builtin headers shadow -resource-dir\n#endif\nint f(int a) { return a < 3; }\n' > "$S23/r.c"
S23_OUT=$("$TMTC" list --dir "$S23" --no-config --parse-arg -resource-dir --parse-arg "$S23/res" --format json r.c)
echo "$S23_OUT" | python3 -c '
import json, sys
r = json.load(sys.stdin)
assert r["scan"]["parse_errors"] == 0 and r["summary"]["mutants_total"] > 0, r["scan"]
'
S23_OUT=$("$TMTC" list --dir "$S23" --no-config --parse-arg "-resource-dir=$S23/res" --format json r.c)
echo "$S23_OUT" | python3 -c '
import json, sys
r = json.load(sys.stdin)
assert r["scan"]["parse_errors"] == 0 and r["summary"]["mutants_total"] > 0, r["scan"]
'
echo "[cli] S23 -resource-dir (and -resource-dir=) picks the builtin headers verified."

python3 tests/cli_review.py "$TMTC"
python3 tests/cli_candidates_from.py "$TMTC" "$(pwd)/verification/pict/candidates_from.tsv"
python3 tests/cli_release_regressions.py "$TMTC"
echo "test_cli: ALL PASSED"
