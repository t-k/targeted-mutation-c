#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

. ./verification/toolchain.lock

if [ -z "${ABI_VERSION:-}" ] || [ -z "${FSTAR_ENTRIES:-}" ] || [ -z "${PAL_KERNELS:-}" ]; then
  echo "ERROR: verification/toolchain.lock is missing required variables" >&2
  exit 1
fi

rt_abi=$(sed -n 's/^#define TMT_RT_ABI_VERSION \([0-9][0-9]*\)u*$/\1/p' src/runtime/tmt_c_rt.h | head -n 1)
if [ "$rt_abi" != "$ABI_VERSION" ]; then
  echo "ERROR: ABI_VERSION in toolchain.lock ($ABI_VERSION) != TMT_RT_ABI_VERSION in tmt_c_rt.h ($rt_abi)" >&2
  exit 1
fi

for entry in $FSTAR_ENTRIES; do
  c_sym=$(printf '%s\n' "$entry" | tr '.' '_')
  if ! grep -Eq "(^|[^A-Za-z0-9_])${c_sym}[(;]" src/generated/Custard.h; then
    echo "ERROR: FSTAR_ENTRIES symbol $entry ($c_sym) not found in src/generated/Custard.h" >&2
    exit 1
  fi
done

for fn in $PAL_KERNELS; do
  if ! grep -Eq "(^|[^A-Za-z0-9_])${fn}\(" src/runtime/tmt_c_rt_core.c; then
    echo "ERROR: PAL_KERNELS function $fn not found in src/runtime/tmt_c_rt_core.c" >&2
    exit 1
  fi
done

echo "toolchain.lock verified: ABI=$ABI_VERSION, all FSTAR_ENTRIES and PAL_KERNELS match source/generated files."
