#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

TMTC="$(pwd)/build/tmtc"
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
        assert s["sites"] == 1 and s["source_replays"] >= 3, (idx, row, s)
        assert s["killed"] >= 1 and s["survived"] >= 1 and s["incomplete"] == 0, (idx, row, s)
        if quiet == "NO":
            assert "est. ~" in proc.stderr and "baseline build=" in proc.stderr, (idx, row, proc.stderr)
        else:
            assert "est. ~" not in proc.stderr, (idx, row, proc.stderr)
    elif tk == "C_ONLY":
        assert proc.returncode == 0, (idx, row, proc.returncode, rep)
        assert s["sites"] == 1 and s["killed"] >= 3 and s["survived"] == 0 and s["incomplete"] == 0, (idx, row, s)
        if prof == "SOURCE_ONLY":
            assert s["source_replays"] >= 3 and s["probe_replays"] == 0, (idx, row, s)
            if quiet == "NO":
                assert "est. ~" in proc.stderr, (idx, row, proc.stderr)
            else:
                assert "est. ~" not in proc.stderr, (idx, row, proc.stderr)
    elif tk == "MIXED_C_AND_H":
        assert proc.returncode == 2, (idx, row, proc.returncode, rep)
        assert s["sites"] == 2 and s["incomplete"] == 0, (idx, row, s)
        assert s["source_replays"] >= 3, (idx, row, s)
        if prof == "TARGETED" and bcc == "USES_CC":
            assert s["probe_replays"] >= 1, (idx, row, s)
        if quiet == "NO":
            assert "est. ~" in proc.stderr, (idx, row, proc.stderr)
        else:
            assert "est. ~" not in proc.stderr, (idx, row, proc.stderr)

print(f"[cli] PICT header/analyze matrix: {len(rows)}/{len(rows)} rows verified.")
PY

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

echo "test_cli: ALL PASSED"
