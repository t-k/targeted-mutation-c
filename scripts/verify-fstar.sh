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

. ./verification/toolchain.lock

# The lock names the tools the proofs were checked with; other versions may accept other proofs
found=$("$fstar" --version | head -n 1)
if [ "$found" != "$FSTAR_VERSION" ]; then
  echo "ERROR: $fstar is $found; toolchain.lock names $FSTAR_VERSION" >&2
  exit 1
fi
if ! "$krml" -version 2>&1 | grep -Fq "$KARAMEL_COMMIT"; then
  echo "ERROR: $krml is not KaRaMeL $KARAMEL_COMMIT (toolchain.lock)" >&2
  exit 1
fi

# --report_assumes misses Pulse's `assume (pure ...)` and `assume val`, so the sources are searched
# for everything that is accepted without a proof. One "<file>:<line text>" per line in the
# allowlist; no proof here needs one.
ASSUME_ALLOWLIST=""
unproved=$(python3 - "$ASSUME_ALLOWLIST" src/fstar/*.fst <<'PY'
import re
import sys

WORD = re.compile(r"(?<![\w'])(?:t?admit\w*|assume\w*|magic|unsafe_coerce|lax)(?![\w'])|--(?:lax|admit\w*)")
allowed = set(filter(None, sys.argv[1].split("\n")))
for path in sys.argv[2:]:
    text = open(path, encoding="utf-8").read()
    kept, depth, i = [], 0, 0
    while i < len(text):   # comments (which nest) become blanks, line breaks stay
        if text.startswith("(*", i) and not text.startswith("(*)", i):
            depth, i = depth + 1, i + 2
        elif depth and text.startswith("*)", i):
            depth, i = depth - 1, i + 2
        elif not depth and text.startswith("//", i):
            i = text.find("\n", i) if "\n" in text[i:] else len(text)
        else:
            kept.append(text[i] if not depth or text[i] == "\n" else " ")
            i += 1
    for number, line in enumerate("".join(kept).split("\n"), 1):
        if WORD.search(line) and f"{path}:{line.strip()}" not in allowed:
            print(f"{path}:{number}: {line.strip()}")
PY
)
if [ -n "$unproved" ]; then
  echo "ERROR: accepted without a proof and not in ASSUME_ALLOWLIST of scripts/verify-fstar.sh:" >&2
  echo "$unproved" >&2
  exit 1
fi

cache="build/fstar-proof"
mkdir -p "$cache"
scratch=$(mktemp -d "$cache/extract.XXXXXX")
trap 'rm -rf "$scratch"' EXIT

modules="TmtCTypes TmtCInterval TmtCPatch TmtCCore"
# F* does not prove a module it only loads, so every source has to be in the list
for file in src/fstar/*.fst; do
  case " $modules " in
    *" $(basename "$file" .fst) "*) ;;
    *) echo "ERROR: $file is not in the list of modules scripts/verify-fstar.sh proves" >&2; exit 1 ;;
  esac
done
for module in $modules; do
  echo "[fstar] verifying $module.fst ..."
  "$fstar" --z3version "$Z3_VERSION" --report_assumes error --warn_error -288 \
    --include src/fstar \
    --cache_checked_modules --cache_dir "$cache" \
    "src/fstar/$module.fst"
done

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
  sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1
  }
  sed -e "s/^CUSTARD_C_SHA256=.*/CUSTARD_C_SHA256=\"$(sha256_of src/generated/Custard.c)\"/" \
      -e "s/^CUSTARD_H_SHA256=.*/CUSTARD_H_SHA256=\"$(sha256_of src/generated/Custard.h)\"/" \
      verification/toolchain.lock > "$scratch/toolchain.lock"
  cat "$scratch/toolchain.lock" > verification/toolchain.lock
  echo "[fstar] updated src/generated/Custard.{c,h} and their hashes in verification/toolchain.lock"
else
  diff -u src/generated/Custard.c "$scratch/stable/Custard.c"
  diff -u src/generated/Custard.h "$scratch/stable/Custard.h"
  echo "[fstar] verified reproducibility of src/generated/Custard.{c,h}"
fi
