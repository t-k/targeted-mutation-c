#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

pal=${PAL_EXE:-$(command -v pal 2>/dev/null || echo "$HOME/.local/share/toolchains/pal/target/release/pal")}
pal_root=${PAL_ROOT:-"$HOME/.local/share/toolchains/pal"}
fstar=${FSTAR_EXE:-$(command -v fstar.exe 2>/dev/null || echo "$HOME/.local/bin/fstar.exe")}

if [ ! -x "$pal" ]; then
  echo "pal binary not found at $pal" >&2
  exit 1
fi
if [ ! -d "$pal_root/pulse" ]; then
  echo "PAL pulse library directory not found at $pal_root/pulse" >&2
  exit 1
fi

cache="build/pal-proof"
mkdir -p "$cache"
scratch=$(mktemp -d "$cache/run.XXXXXX")
trap 'rm -rf "$scratch"' EXIT

verify_kernel() {
  label=$1
  src=$2
  shift 2
  out="$scratch/$label"
  mkdir -p "$out"
  echo "[pal] $label ($*) ..."
  only_args=""
  for fn in "$@"; do
    only_args="$only_args --only-function $fn"
  done
  # shellcheck disable=SC2086
  "$pal" -q --portable -Isrc/runtime -DC2PULSE $only_args "$src" -o "$out"
  for fn in "$@"; do
    verified=0
    for fst in "$out/Func_${fn}.fst" "$out/FuncImpl_${fn}.fst"; do
      if [ -f "$fst" ]; then
        "$fstar" --report_assumes error --z3rlimit 30 --warn_error -241-247-271-288 \
          --include "$pal_root/pulse" --include "$out" \
          --cache_checked_modules --cache_dir "$cache" "$fst"
        verified=1
      fi
    done
    if [ "$verified" -eq 0 ]; then
      echo "[pal] ERROR: no generated .fst found for function '$fn' in $out" >&2
      ls -la "$out" >&2
      exit 1
    fi
  done
  echo "[pal] $label ... OK"
}

. ./verification/toolchain.lock

if [ -z "${PAL_KERNELS:-}" ]; then
  echo "ERROR: PAL_KERNELS is empty in verification/toolchain.lock" >&2
  exit 1
fi

# shellcheck disable=SC2086
verify_kernel "tmt_c_rt_core.c" "src/runtime/tmt_c_rt_core.c" $PAL_KERNELS

count=0
for _fn in $PAL_KERNELS; do
  count=$((count + 1))
done
echo "All $count C-with-PAL runtime kernels verified successfully."
