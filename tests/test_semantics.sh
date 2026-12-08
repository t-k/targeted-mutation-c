#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

TMTC="$(pwd)/${TMT_BUILD_DIR:-build}/tmtc"
TMPDIR_TEST=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST"' EXIT

# Fixture covering C11 semantics traps:
# 1. Mixed signed/unsigned 32-bit comparison: (int)-1 == (unsigned)UINT_MAX -> true
# 2. int64_t vs 2147483647 (must not overflow 32-bit int when incrementing threshold)
# 3. NaN unordered float comparison
# 4. Short-circuit boundary guard: pos < len && buf[pos] != '}'
# 5. Logical operand value: return (2 && 3) -> 1
# 6. Volatile operand (must not be double-evaluated)
# 7. Macro-expanded operator (must be skipped safely)
cat > "$TMPDIR_TEST/sem.c" <<'EOF'
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#define MACRO_LT(a, b) ((a) < (b))

static int mixed_sign_eq(int x, unsigned int y) {
  return x == y;
}

static int i64_near_i32_max(int64_t x) {
  return x < 2147483647;
}

static int nan_lt(double x) {
  return x < 1.0;
}

static int short_circuit_guard(const char *buf, int len, int pos) {
  return pos < len && buf[pos] != '}';
}

static int logic_val(int a, int b) {
  return a && b;
}

static int ptr_order_cmp(const int *arr) {
  const int *p = arr;
  return p < p + 1;
}

static int float_int_round(float f, int i) {
  return f == i;
}

static int user_var_tmt_m(int b) {
  int tmt_m_ = 1;
  return tmt_m_ && b;
}

static int volatile_reads = 0;
static volatile int g_vol = 5;
static int read_vol(void) {
  volatile_reads++;
  return g_vol;
}

static int check_vol(void) {
  return g_vol < 10;
}

static int check_macro(int a, int b) {
  return MACRO_LT(a, b);
}

int main(void) {
  assert(mixed_sign_eq(-1, UINT_MAX) == 1);
  assert(mixed_sign_eq(0, 1u) == 0);

  assert(i64_near_i32_max(2147483646LL) == 1);
  assert(i64_near_i32_max(2147483647LL) == 0);
  assert(i64_near_i32_max(2147483648LL) == 0);

  double qnan = NAN;
  assert(nan_lt(qnan) == 0);
  assert(nan_lt(0.5) == 1);
  assert(nan_lt(2.0) == 0);

  const char buf[3] = { 'a', 'b', '}' };
  assert(short_circuit_guard(buf, 3, 0) == 1);
  assert(short_circuit_guard(buf, 3, 2) == 0);
  assert(short_circuit_guard(buf, 3, 3) == 0); /* must not dereference buf[3] */

  assert(logic_val(2, 3) == 1);
  assert(logic_val(0, 3) == 0);

  int arr[2] = { 10, 20 };
  assert(ptr_order_cmp(arr) == 1);
  assert(float_int_round(16777216.0f, 16777217) == 1);
  assert(user_var_tmt_m(1) == 1);
  assert(user_var_tmt_m(0) == 0);

  assert(check_vol() == 1);
  assert(read_vol() == 5 && volatile_reads == 1);
  assert(check_macro(1, 2) == 1);
  return 0;
}
EOF

echo "[semantics] running targeted-mutation-c --full on C11 semantics fixture..."
set +e
"$TMTC" analyze \
  --dir "$TMPDIR_TEST" \
  --full \
  --include "sem.c" \
  --build-cmd '$CC -std=c11 -O1 -Wall -Wextra -Wno-sign-compare -Werror sem.c -lm -o sem_bin' \
  --test-cmd './sem_bin' \
  --format json \
  --out "$TMPDIR_TEST/report.json"
RC=$?
set -e

echo "[semantics] exit code: $RC"
python3 - "$TMPDIR_TEST/report.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["evaluation"] == "complete", f"Expected complete evaluation, got {r}"
s = r["summary"]
assert s["incomplete"] == 0, f"Unexpected incomplete: {s}"
assert s["killed"] > 0, f"Expected killed mutants, got {s}"
# Verify int64_t < 2147483647 generated 2147483648LL (no 32-bit overflow, no <stdint.h> required!)
repls = [f["replacement"] for f in r["findings"]]
assert any("2147483648LL" in x for x in repls), f"Missing 2147483648LL in {repls}"
# Verify logical operand uses !!(a)
assert any("!!(a)" in x for x in repls), f"Missing !!(a) in {repls}"
print(f"[semantics] OK: {s['sites']} sites, {s['killed']} killed, {s['survived']} survived, 0 incomplete")
PY
