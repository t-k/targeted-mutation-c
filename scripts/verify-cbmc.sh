#!/bin/sh
# Bounded checks, with CBMC, of new C that PAL cannot hold (verification/unproved-c.tsv).
#
# Each check runs on the source and must pass, then on copies with one line broken, each of which must fail
# the property that line serves, and nothing unrelated: a copy that fails for another reason shows nothing.
#
# CBMC_JOBS sets the number of checks run at a time (default 4).
set -eu
cd "$(dirname "$0")/.."

clang=${CBMC_CC:-/usr/bin/clang}

# Internal: one check (started by xargs below).
# --check <directory> <name> <harness> <function> <length> <source> <property that fails> <others that may>, or - -
if [ "${1:-}" = "--check" ]; then
  dir=$2 name=$3 harness=$4 function=$5 length=$6 source=$7 property=$8 others=$9
  [ "$others" != - ] || others=$property
  # The inline <ctype.h> of macOS reads a table CBMC does not have; without it CBMC uses its own model
  "$clang" -E -D_DONT_USE_CTYPE_INLINE_ -DSOURCE_C="\"$source\"" -DLINE_LEN="$length" -Isrc/generated -Isrc/runtime \
    -Isrc/c -I"$LLVM_INC" "verification/cbmc/$harness" -o "$dir/$name.i"
  # Every loop walks the line, or a name of up to 6 or a number of 8 digits; --unwinding-assertions tells if not
  unwind=$((length + 2))
  [ "$unwind" -ge 9 ] || unwind=9
  rc=0
  # CBMC preprocesses its library with the first gcc of PATH
  PATH="/usr/bin:$PATH" cbmc "$dir/$name.i" --function "$function" --unwind "$unwind" --unwinding-assertions \
    --drop-unused-functions >"$dir/$name.log" 2>&1 || rc=$?
  failures=$(grep -E '^\[.*: FAILURE$' "$dir/$name.log" || true)
  if grep -q 'preprocessing failed' "$dir/$name.log"; then
    :
  elif [ "$property" = - ]; then
    # Every property is there and holds
    if [ "$rc" -eq 0 ] && [ -z "$failures" ] && grep -q '^VERIFICATION SUCCESSFUL' "$dir/$name.log"; then
      echo "[cbmc] $function, $length bytes ... OK"
      exit 0
    fi
  # 10: a property failed
  elif [ "$rc" -eq 10 ] && printf '%s\n' "$failures" | grep -Eq "$property" &&
       ! printf '%s\n' "$failures" | grep -Evq "$property|$others"; then
    echo "[cbmc] $function of a copy with a broken $name ... refused by its property, as expected"
    exit 0
  fi
  echo "[cbmc] ERROR: $name: expected ${property} to fail (-: nothing), cbmc exited $rc:" >&2
  if [ -n "$failures" ]; then printf '%s\n' "$failures" >&2; else tail -5 "$dir/$name.log" >&2; fi
  exit 1
fi

command -v cbmc >/dev/null 2>&1 || { echo "cbmc not found" >&2; exit 1; }
LLVM_INC=${LLVM_INC:-$(/opt/homebrew/opt/llvm@22/bin/llvm-config --includedir 2>/dev/null || llvm-config --includedir)}
export LLVM_INC
mkdir -p build
scratch=$(mktemp -d build/cbmc.XXXXXX)
trap 'rm -rf "$scratch"' EXIT
root=$(pwd)

# all <name> <harness> <function> <source> <longest line>: every length up to the longest
all() {
  length=0
  while [ "$length" -le "$5" ]; do
    echo "$1_$length $2 $3 $length $root/$4 - -"
    length=$((length + 1))
  done
}
{
  # [[kotlin]], ["kotlin"], ["\u0063"] and [rust."a"] have 10 bytes
  all section section_lines.c check_read_section src/c/config.c 10
  all value section_lines.c check_skip_foreign_line src/c/config.c 9
  all join join_lines.c check_join_lines src/c/candidates.c 6
} >"$scratch/jobs"

# <name>:<length>:<property that has to fail>:<others that may>:<function>:<sed command>, the length being one
# that shows it. A read past the line leaves everything after it open.
while IFS=: read -r name length property others fn edit; do
  case $fn in
    read_section) harness=section_lines.c check=check_read_section source=src/c/config.c ;;
    skip_foreign_line) harness=section_lines.c check=check_skip_foreign_line source=src/c/config.c ;;
    *) harness=join_lines.c check=check_join_lines source=src/c/candidates.c ;;
  esac
  sed -e "/^static [a-z0-9_ ]*\**$fn(/,/^}/$edit" "$source" >"$scratch/$name.c"
  if cmp -s "$source" "$scratch/$name.c"; then
    echo "[cbmc] ERROR: the $name copy equals the original: update its sed command" >&2
    exit 1
  fi
  echo "$name $harness $check $length $root/$scratch/$name.c $property $others" >>"$scratch/jobs"
done <<'EOF_BROKEN'
line_end:2:^.skip_foreign_line.pointer_dereference:^.skip_foreign_line.unwind|scan.(state|depth):skip_foreign_line:s/ \&\& p\[1\] \&\& / \&\& /
run:5:scan.(state|depth):-:skip_foreign_line:s/run < 5/run < 3/
subsection:5:section.(own|unknown):-:read_section:s/array || dotted/array/
table_array:5:section.(own|unknown):-:read_section:s/array || dotted/dotted/
name_grammar:5:section.(own|foreign|unknown):-:read_section:s/if (state != TMT_KEY_BARE \&\& state != TMT_KEY_AFTER)/if (state == TMT_KEY_BAD)/
foreign_name:6:section.(foreign|unknown):-:read_section:s/ \&\& !dotted \&\& len_first/ \&\& len_first/
quoted_name:5:section.(own|unknown):-:read_section:s/const bool text = state == TMT_KEY_BARE || .*/const bool text = state == TMT_KEY_BARE;/
escaped_name:8:section.(own|unknown):-:read_section:s/code < 128 ? (uint8_t)code : 0/0/
carriage_return:2:joined.(length|text):-:join_lines:s/ \&\& \*end != '\\r'//
blanks:3:joined.(length|text):-:join_lines:s/ \\t\\v\\f/ /
EOF_BROKEN

xargs -n 7 -P "${CBMC_JOBS:-4}" sh scripts/verify-cbmc.sh --check "$scratch" <"$scratch/jobs"
echo "verify-cbmc: ALL PASSED"
