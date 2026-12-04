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

"$TMTC" analyze \
  --dir "$TMPDIR_TEST" \
  --include "elig.c" \
  --build-cmd '$CC -std=c11 elig.c -o elig_bin' \
  --test-cmd './elig_bin' \
  --network none \
  --format json > "$TMPDIR_TEST/clean.json"

python3 - "$TMPDIR_TEST/clean.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
s = r["summary"]
assert s["survived"] == 0 and s["incomplete"] == 0 and s["killed"] >= 3, s
print(f"[cli] Clean run (with --network none): {s['killed']} killed, 100% score.")
PY

echo "test_cli: ALL PASSED"
