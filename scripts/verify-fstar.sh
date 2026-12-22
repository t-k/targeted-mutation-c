#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

fstar=${FSTAR_EXE:-$(command -v fstar.exe 2>/dev/null || echo "$HOME/.local/bin/fstar.exe")}
krml=${KARAMEL_EXE:-$(command -v krml 2>/dev/null || echo "$HOME/.local/bin/krml")}

if [ ! -x "$fstar" ]; then
  echo "fstar.exe not found at $fstar" >&2
  exit 1
fi
if [ ! -x "$krml" ]; then
  echo "krml not found at $krml" >&2
  exit 1
fi

update=""
if [ "${1:-}" = "--update" ]; then
  update="--update"
fi

cache="build/fstar-proof"
mkdir -p "$cache"
scratch=$(mktemp -d "$cache/extract.XXXXXX")
trap 'rm -rf "$scratch"' EXIT

for module in TmtCTypes TmtCInterval TmtCPatch TmtCCore; do
  echo "[fstar] verifying $module.fst ..."
  "$fstar" --report_assumes error --warn_error -288 \
    --include src/fstar \
    --cache_checked_modules --cache_dir "$cache" \
    "src/fstar/$module.fst"
done

. ./verification/toolchain.lock

if [ -z "${FSTAR_ENTRIES:-}" ]; then
  echo "ERROR: FSTAR_ENTRIES is empty in verification/toolchain.lock" >&2
  exit 1
fi

echo "[fstar] extracting KaRaMeL C11 ..."
entry_args=""
for entry in $FSTAR_ENTRIES; do
  entry_args="$entry_args --custard_entry $entry"
done
# shellcheck disable=SC2086
"$fstar" --include src/fstar --cache_dir "$cache" --codegen KrmlC \
  $entry_args \
  -o "$scratch/core.krml" src/fstar/TmtCCore.fst

"$krml" -minimal -drop Prims -ftail-calls \
  -add-early-include '"tmt_krml_runtime.h"' \
  -skip-compilation -tmpdir "$scratch" "$scratch/core.krml"

if grep -q 'custard_init_globals' "$scratch/Custard.h"; then
  echo "ERROR: extracted core must not require shared mutable initialization (custard_init_globals)" >&2
  exit 1
fi

mkdir -p "$scratch/stable"
for file in Custard.c Custard.h; do
  sed 's/[[:blank:]]*$//; /KaRaMeL invocation:/d; ${/^$/d;}' "$scratch/$file" > "$scratch/stable/$file"
done

if [ "$update" = "--update" ]; then
  mkdir -p src/generated
  cp "$scratch/stable/Custard.c" "$scratch/stable/Custard.h" src/generated/
  echo "[fstar] updated src/generated/Custard.{c,h}"
else
  diff -u src/generated/Custard.c "$scratch/stable/Custard.c"
  diff -u src/generated/Custard.h "$scratch/stable/Custard.h"
  echo "[fstar] verified reproducibility of src/generated/Custard.{c,h}"
fi
