#!/bin/sh
# Proves the C-with-PAL kernels listed in verification/toolchain.lock.
#
# PAL exits 0 even when it drops a contract or replaces a body with admit(), and F* accepts the
# result, so the translation is checked before any proof counts. Two broken copies of the kernels
# go through the same steps to show that the checks still reject them.
#
# PAL_JOBS sets the number of proofs run at a time (default 4).
set -eu
cd "$(dirname "$0")/.."

pal=${PAL_EXE:-$(command -v pal 2>/dev/null || echo "$HOME/.local/share/toolchains/pal/target/release/pal")}
pal_root=${PAL_ROOT:-"$HOME/.local/share/toolchains/pal"}
fstar=${FSTAR_EXE:-$(command -v fstar.exe 2>/dev/null || echo "$HOME/.local/bin/fstar.exe")}
cache="build/pal-proof"
source_file="src/runtime/tmt_c_rt_core.c"
. ./verification/toolchain.lock

# Internal: prove one generated module (started by xargs below).
# "pass" wants a proof; "fail" wants the proof itself refused (Error 19), not some other error.
if [ "${1:-}" = "--prove" ]; then
  dir=$2 module=$3 want=$4
  log="$dir/$module.log"
  rc=0
  checked="$cache/checked/$module"
  [ "$want" = pass ] || checked="$dir/checked"
  mkdir -p "$checked"
  "$fstar" --z3version "$Z3_VERSION" --report_assumes error --z3rlimit 30 --warn_error -241-247-271-288 \
    --include "$pal_root/pulse" --include "$dir" \
    --cache_checked_modules --cache_dir "$checked" "$dir/$module.fst" >"$log" 2>&1 || rc=$?
  if [ "$want" = pass ] && [ "$rc" -eq 0 ]; then
    echo "[pal] $module ... OK"
  elif [ "$want" = fail ] && [ "$rc" -ne 0 ] && grep -q 'Error 19' "$log"; then
    echo "[pal] $module with a wrong operator ... refused, as expected"
  else
    echo "[pal] ERROR: $module: expected the proof to $want, F* exited $rc" >&2
    cat "$log" >&2
    exit 1
  fi
  exit 0
fi

if [ ! -x "$pal" ]; then
  echo "pal binary not found at $pal" >&2
  exit 1
fi
if [ ! -d "$pal_root/pulse" ]; then
  echo "PAL pulse library directory not found at $pal_root/pulse" >&2
  exit 1
fi
if [ ! -x "$fstar" ]; then
  echo "fstar.exe not found at $fstar" >&2
  exit 1
fi

if [ -z "${PAL_KERNELS:-}" ]; then
  echo "ERROR: PAL_KERNELS is empty in verification/toolchain.lock" >&2
  exit 1
fi

mkdir -p "$cache"
scratch=$(mktemp -d "$cache/run.XXXXXX")
trap 'rm -rf "$scratch"' EXIT

only_args=""
for fn in $PAL_KERNELS; do
  only_args="$only_args --only-function $fn"
done

# translate <C file> <output directory>: fails unless every kernel came through whole
translate() {
  mkdir -p "$2"
  # shellcheck disable=SC2086
  if ! "$pal" --portable -Isrc/runtime -DC2PULSE $only_args "$1" -o "$2" >"$2/pal.log" 2>&1; then
    echo "PAL failed on $1"
    return 1
  fi
  if grep -E '^error' "$2/pal.log"; then
    echo "PAL reported errors on $1"
    return 1
  fi
  if [ ! -f "$2/TranslationErrors.fst" ] ||
     grep -vE '^[[:space:]]*(module TranslationErrors)?[[:space:]]*$' "$2/TranslationErrors.fst"; then
    echo "TranslationErrors.fst is missing or lists translation errors"
    return 1
  fi
  # Nothing generated from these sources needs an assumption, so there is no allowlist
  if grep -nE 'contract (is )?(dropped|weakened)|(^|[^A-Za-z0-9_])(t?admit[A-Za-z0-9_]*|assume|magic|unsafe_coerce)([^A-Za-z0-9_]|$)|--(lax|admit)' \
       "$2"/*.fst $(find "$2" -name '*.fsti'); then
    echo "the generated modules drop a contract or assume what they should prove"
    return 1
  fi
  for t_fn in $PAL_KERNELS; do
    t_file=""
    for t_try in "$2/Func_$t_fn.fst" "$2/FuncImpl_$t_fn.fst"; do
      if [ -f "$t_try" ]; then t_file=$t_try; fi
    done
    if [ -z "$t_file" ]; then
      echo "no generated .fst for $t_fn"
      return 1
    fi
    # Memory safety alone is not a contract: the postcondition has to say something about the result
    if ! awk '/^ *ensures/ { on = 1 } /^\{/ { exit } on && /pure \(|rewrites_to / { found = 1 } END { exit !found }' "$t_file"; then
      echo "$t_fn has no postcondition"
      return 1
    fi
  done
}

echo "[pal] translating $source_file ..."
if ! translate "$source_file" "$scratch/kernels" >"$scratch/gate.log"; then
  echo "[pal] ERROR: translation of $source_file rejected:" >&2
  cat "$scratch/gate.log" >&2
  cat "$scratch/kernels/pal.log" >&2
  exit 1
fi

# A contract no body can meet, over a call PAL does not know: PAL still exits 0
sed -e 's/^  _ensures(return == ((uint64_t)v ^ .*$/  _ensures(return == 7)/' \
    -e 's/^  return ((uint64_t)v) ^ .*$/  return (uint64_t)__builtin_popcount((unsigned)v);/' \
    "$source_file" > "$scratch/bogus_contract.c"
# A wrong operator in the u32 comparison
sed -e '/^int tmt_rt_eval_cmp_u32_op(/,/^}/s/return lhs < rhs ?/return lhs <= rhs ?/' \
    "$source_file" > "$scratch/wrong_operator.c"
for broken in bogus_contract wrong_operator; do
  if cmp -s "$source_file" "$scratch/$broken.c"; then
    echo "[pal] ERROR: the $broken copy equals the original: update the sed above" >&2
    exit 1
  fi
done
if translate "$scratch/bogus_contract.c" "$scratch/bogus" >/dev/null; then
  echo "[pal] ERROR: a bogus contract over an untranslatable body was accepted" >&2
  exit 1
fi
echo "[pal] bogus contract over an untranslatable body ... rejected, as expected"
if ! translate "$scratch/wrong_operator.c" "$scratch/wrong" >"$scratch/gate.log"; then
  echo "[pal] ERROR: the copy with a wrong operator did not translate:" >&2
  cat "$scratch/gate.log" >&2
  exit 1
fi

# Every generated module is proved, the struct layouts included: F* only loads what it is not
# given by name, without checking it.
for file in "$scratch"/kernels/*.fst; do
  module=$(basename "$file" .fst)
  case $module in
    TranslationErrors) ;;
    *) echo "$scratch/kernels $module pass" ;;
  esac
done > "$scratch/jobs"
echo "$scratch/wrong Func_tmt_rt_eval_cmp_u32_op fail" >> "$scratch/jobs"
xargs -n 3 -P "${PAL_JOBS:-4}" sh scripts/verify-pal.sh --prove < "$scratch/jobs"

count=0
for _fn in $PAL_KERNELS; do
  count=$((count + 1))
done
echo "All $count C-with-PAL runtime kernels verified successfully."
