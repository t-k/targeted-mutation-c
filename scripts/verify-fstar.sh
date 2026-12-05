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

echo "[fstar] extracting KaRaMeL C11 ..."
"$fstar" --include src/fstar --cache_dir "$cache" --codegen KrmlC \
  --custard_entry TmtCTypes.flip_cmp_op \
  --custard_entry TmtCTypes.negate_cmp_op \
  --custard_entry TmtCTypes.compute_exit_code \
  --custard_entry TmtCInterval.obs_wf_check_u64 \
  --custard_entry TmtCInterval.merge_obs_u64 \
  --custard_entry TmtCInterval.synthesize_u64 \
  --custard_entry TmtCInterval.synthesize_i64 \
  --custard_entry TmtCInterval.synthesize_u32 \
  --custard_entry TmtCInterval.synthesize_i32 \
  --custard_entry TmtCInterval.eval_order_mask_agrees \
  --custard_entry TmtCInterval.is_equiv_threshold_to_boundary_u64 \
  --custard_entry TmtCPatch.validate_and_measure_spans \
  --custard_entry TmtCPatch.apply_spans \
  --custard_entry TmtCCore.core_abi_version \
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
