#!/bin/sh
# Proves the C-with-PAL kernels listed in verification/toolchain.lock.
#
# PAL exits 0 even when it drops a contract or replaces a body with admit(), and F* accepts the
# result, so the translation is checked before any proof counts. Broken copies of the kernels go
# through the same steps to show that the checks still reject them.
#
# PAL_JOBS sets the number of proofs run at a time (default 4).
set -eu
cd "$(dirname "$0")/.."

pal=${PAL_EXE:-$(command -v pal 2>/dev/null || echo "$HOME/.local/share/toolchains/pal/target/release/pal")}
pal_root=${PAL_ROOT:-"$HOME/.local/share/toolchains/pal"}
fstar=${FSTAR_EXE:-$(command -v fstar.exe 2>/dev/null || echo "$HOME/.local/bin/fstar.exe")}
cache="build/pal-proof"
source_file="src/runtime/tmt_c_rt_core.c"
policy_file="src/c/tmt_gate_policy.h"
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
    echo "[pal] $module of a broken copy ... refused, as expected"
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
if [ -z "${PAL_POLICY_KERNELS:-}" ]; then
  echo "ERROR: PAL_POLICY_KERNELS is empty in verification/toolchain.lock" >&2
  exit 1
fi
# Every function of the policy header has a contract: one left out of the list would not be proved
for fn in $(sed -n 's/^static inline [a-z0-9_]* \([a-z0-9_]*\)(.*/\1/p' "$policy_file"); do
  case " $PAL_POLICY_KERNELS " in
    *" $fn "*) ;;
    *) echo "ERROR: $fn of $policy_file is not in PAL_POLICY_KERNELS (verification/toolchain.lock)" >&2; exit 1 ;;
  esac
done

mkdir -p "$cache"
scratch=$(mktemp -d "$cache/run.XXXXXX")
trap 'rm -rf "$scratch"' EXIT

# translate <C file> <output directory> <kernels>: fails unless every kernel came through whole
translate() {
  mkdir -p "$2"
  only_args=""
  for t_fn in $3; do
    only_args="$only_args --only-function $t_fn"
  done
  # shellcheck disable=SC2086
  if ! "$pal" --portable -Isrc/runtime -Isrc/c -DC2PULSE $only_args "$1" -o "$2" >"$2/pal.log" 2>&1; then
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
  for t_fn in $3; do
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

# translate_or_stop <C file> <output directory> <kernels>
translate_or_stop() {
  echo "[pal] translating $1 ..."
  if ! translate "$1" "$2" "$3" >"$scratch/gate.log"; then
    echo "[pal] ERROR: translation of $1 rejected:" >&2
    cat "$scratch/gate.log" >&2
    cat "$2/pal.log" >&2
    exit 1
  fi
}
translate_or_stop "$source_file" "$scratch/kernels" "$PAL_KERNELS"
translate_or_stop "$policy_file" "$scratch/policy" "$PAL_POLICY_KERNELS"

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
if translate "$scratch/bogus_contract.c" "$scratch/bogus" "$PAL_KERNELS" >/dev/null; then
  echo "[pal] ERROR: a bogus contract over an untranslatable body was accepted" >&2
  exit 1
fi
echo "[pal] bogus contract over an untranslatable body ... rejected, as expected"
if ! translate "$scratch/wrong_operator.c" "$scratch/wrong" "$PAL_KERNELS" >"$scratch/gate.log"; then
  echo "[pal] ERROR: the copy with a wrong operator did not translate:" >&2
  cat "$scratch/gate.log" >&2
  exit 1
fi

# Broken copies, one function each: "<function>:<sed command>". The first misses a call after a macro, the
# second lets the signal mutants run when they are all there is, tmt_toml_step closes a string after three of
# its four quotes. Those named tmt_rt_ are kernels of the runtime, the others decisions of the policy header.
while IFS=: read -r fn edit; do
  case $fn in
    tmt_rt_*) original=$source_file kernels=$PAL_KERNELS copy="$scratch/$fn.c" ;;
    *) original=$policy_file kernels=$PAL_POLICY_KERNELS copy="$scratch/$fn.h" ;;
  esac
  sed -e "/ $fn(/,/^}/$edit" "$original" > "$copy"
  if cmp -s "$original" "$copy"; then
    echo "[pal] ERROR: the broken copy for $fn equals the original: update its sed command" >&2
    exit 1
  fi
  if ! translate "$copy" "$scratch/broken_$fn" "$kernels" >"$scratch/gate.log"; then
    echo "[pal] ERROR: the broken copy for $fn did not translate:" >&2
    cat "$scratch/gate.log" >&2
    exit 1
  fi
  module=Func_$fn
  [ -f "$scratch/broken_$fn/$module.fst" ] || module=FuncImpl_$fn # one with a loop
  echo "$scratch/broken_$fn $module fail" >> "$scratch/broken_jobs"
done <<'EOF_BROKEN'
tmt_reuse_kill:s/return previous == TMT_V_KILLED .*;/return same_mutation;/
tmt_signal_use:s/if (called) return true;/if (called) return !idle;/
tmt_signal_plan:s/^  return TMT_SIGNAL_REFUSE_RUN;/  return TMT_SIGNAL_RUN_ALL;/
tmt_site_recorded:s/return site - first < count;/return site - first <= count;/
tmt_checkpoint_digit:s/c > 53u/c >= 52u/
tmt_test_execution_error:s/if (resource || sigkill)/if (sigkill)/
tmt_ar_body_fits:s/return size % 2u <= remaining - size;/return true;/
tmt_unscored_candidate:s/return v == TMT_V_UNREACHED/return v == TMT_V_KILLED/
tmt_cmake_probe:s/if (!private_dir) return false;/if (!private_dir) return true;/
tmt_cmake_metadata:s/return internal || control;/return internal;/
tmt_checkpoint_reusable:s/v == TMT_V_NON_VIABLE/v == TMT_V_TIMEOUT/
tmt_baseline_may_write:s/^  return ignored == total;$/  return ignored > 0u;/
tmt_path_value:s/if (first == '-')/if (first == '-' \&\& len > 2u)/
tmt_section_class:s/if (tmt_name_is_go(n, len)) return TMT_SECTION_FOREIGN;/if (tmt_name_is_go(n, len)) return TMT_SECTION_OWN;/
tmt_key_plain:s/if (c == '.' \&\& state != TMT_KEY_START)/if (c == '.')/
tmt_key_quoted:s/if (state == 9u) return TMT_KEY_BASIC;/if (state == 10u) return TMT_KEY_BASIC;/
tmt_key_next:s/if (state <= TMT_KEY_AFTER)/if (state < TMT_KEY_AFTER)/
tmt_hex_next:s/if (c >= 'a' \&\& c <= 'f') return code \* 16u + ((uint32_t)c - 87u);/if (c >= 'a' \&\& c <= 'f') return code * 16u + ((uint32_t)c - 86u);/
tmt_is_scalar_value:s/return code > 57343u;/return code >= 57343u;/
tmt_toml_state_next:s/if (state == TMT_TOML_ML_BASIC \&\& c == '"' \&\& run >= 3u)/if (state == TMT_TOML_ML_BASIC \&\& c == '"')/
tmt_toml_step:s/if (run < 5u) return run;/if (run < 5u) return 3u;/
tmt_profile_has_rule:s/if (rule == TMT_RULE_CMP_MARGIN) return !no_bounds;/if (rule == TMT_RULE_CMP_MARGIN) return true;/
tmt_strong_mutant:s/if (pointer) return false;/if (pointer) return mode == 1u;/
tmt_arith_swap:s/if (floating) return TMT_ARITH_SUB;/if (floating) return right_zero ? TMT_ARITH_NONE : TMT_ARITH_SUB;/
tmt_switch_refusal:s/if (floating) return TMT_SWITCH_FLOATING;/if (floating) return TMT_SWITCH_OK;/
tmt_switches_fit:s/if (used > limit) return false;/if (used > limit) return true;/
tmt_probe_shows_change:s/if (rule == TMT_RULE_ARITH_OP) return true;/if (rule == TMT_RULE_ARITH_OP) return false;/
tmt_rule_is_switched:s/if (rule == TMT_RULE_UNARY_OP) return true;/if (rule == TMT_RULE_BITWISE_OP) return true;/
tmt_same_span_depth:s/return 1u;/return 2u;/
tmt_inside_larger_span:s/(a < s || b > e)/(a < s \&\& b > e)/
tmt_longest_underscores:s/else run = 0u;/else run = 1u;/
tmt_log_append_chunk:s/if (chunk > limit - written) return limit - written;/if (chunk > limit - written) return chunk;/
tmt_sanitizer_baseline_log_should_write:s/return requested \&\& !passed \&\& !interrupted;/return requested \&\& !passed;/
tmt_probe_serves:s/if (site == TMT_RULE_COND_CONST) return made == TMT_RULE_COND_NEGATE;/if (site == TMT_RULE_COND_CONST) return made == TMT_RULE_COND_CONST;/
tmt_rt_truth_next:s/if (mode == TMT_TRUTH_FLIP || mode == TMT_TRUTH_DROP_NOT)/if (mode == TMT_TRUTH_FLIP || mode == TMT_TRUTH_SKIP)/
tmt_rt_arith_differs_i64:s/r != 1 \&\& r != -1/r != 1/
tmt_rt_arith_differs_u64:s/return ((l + r) \& mask) != ((l - r) \& mask)/return l + r != l - r/
EOF_BROKEN

# Every generated module is proved, the struct layouts included: F* only loads what it is not
# given by name, without checking it.
for file in "$scratch"/kernels/*.fst "$scratch"/policy/*.fst; do
  module=$(basename "$file" .fst)
  case $module in
    TranslationErrors) ;;
    *) echo "$(dirname "$file") $module pass" ;;
  esac
done > "$scratch/jobs"
cat "$scratch/broken_jobs" >> "$scratch/jobs"
echo "$scratch/wrong Func_tmt_rt_eval_cmp_u32_op fail" >> "$scratch/jobs"
xargs -n 3 -P "${PAL_JOBS:-4}" sh scripts/verify-pal.sh --prove < "$scratch/jobs"

count=0
for _fn in $PAL_KERNELS $PAL_POLICY_KERNELS; do
  count=$((count + 1))
done
echo "All $count C-with-PAL kernels verified successfully."
