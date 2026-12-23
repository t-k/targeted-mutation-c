#!/bin/sh
# Checks every table in verification/pict with pict-check: each row is allowed by the model, every
# pair the model allows is covered, and the mandatory rows (<name>.seed.tsv) are there.
# Also names the tables no test reads. PICT_JOBS sets the number of checks at a time (default 4).
set -eu
cd "$(dirname "$0")/.."
check=${PICT_CHECK_EXE:-$(command -v pict-check 2>/dev/null || echo "$HOME/.local/bin/pict-check")}
dir=verification/pict

# Internal: check one table (started by xargs below)
if [ "${1:-}" = "--check" ]; then
  name=$2
  model="$dir/$name.pict"
  [ -f "$model" ] || model="$dir/$name.model"
  for file in "$model" "$dir/$name.seed.tsv" "$dir/$name.tsv"; do
    if [ ! -f "$file" ]; then
      echo "ERROR: $name: $file is missing" >&2
      exit 1
    fi
  done
  if ! out=$("$check" "$model" "$dir/$name.seed.tsv" "$dir/$name.tsv" 2>&1); then
    echo "ERROR: $name: the table does not match its model:" >&2
    echo "$out" >&2
    exit 1
  fi
  echo "[pict] $name: ${out#pict-check: }"
  exit 0
fi

if [ ! -x "$check" ]; then
  echo "pict-check not found at $check" >&2
  exit 1
fi
if ! command -v pict >/dev/null 2>&1; then
  echo "pict not found on PATH" >&2
  exit 1
fi

# Tables that only record how a set of hand-written tests was chosen. A new table has to be read by
# a test: a matrix nothing runs does not test anything.
RECORD_ONLY="audit_hardening review_cross_check"

names=$(find "$dir" \( -name '*.pict' -o -name '*.model' -o -name '*.tsv' \) |
        sed -e 's|.*/||' -e 's/\.pict$//' -e 's/\.model$//' -e 's/\.tsv$//' -e 's/\.seed$//' | sort -u)
[ -n "$names" ] || { echo "ERROR: no tables in $dir" >&2; exit 1; }

for name in $names; do
  read_by_test=0
  if grep -rqw --include='*.py' --include='*.sh' --include='*.c' "$name\.tsv" tests; then read_by_test=1; fi
  case " $RECORD_ONLY " in
    *" $name "*)
      if [ "$read_by_test" -eq 1 ]; then
        echo "ERROR: a test reads $name.tsv now: take it out of RECORD_ONLY in scripts/verify-pict.sh" >&2
        exit 1
      fi
      echo "[pict] note: no test reads $name.tsv (RECORD_ONLY)"
      ;;
    *)
      if [ "$read_by_test" -eq 0 ]; then
        echo "ERROR: no test reads $dir/$name.tsv" >&2
        exit 1
      fi
      ;;
  esac
done

echo "$names" | xargs -n 1 -P "${PICT_JOBS:-4}" sh scripts/verify-pict.sh --check
echo "All $(echo "$names" | wc -l | tr -d ' ') PICT tables match their models."
