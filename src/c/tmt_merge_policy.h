#ifndef TMT_MERGE_POLICY_H
#define TMT_MERGE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* Pure policy for folding "build copies": the same source mutant (same file,
 * span and replacement) compiled into several objects, e.g. one source linked
 * into a test binary and a CLI binary. Shared by campaign.c and test_core.c.
 *
 * A real source mutation changes every copy at once, so the copies are one
 * mutant. The merged verdict is the strongest evidence any copy produced:
 *   killed > indeterminate > survived (gap) > non-viable > unreached > ignored.
 * Indeterminate outranks a gap so that an unfinished copy is never reported
 * as a confirmed survivor (fail-closed). Verdict codes mirror tmt_internal.h. */

static inline int tmt_copy_verdict_rank(uint32_t verdict) {
  switch (verdict) {
    case 1u:  return 60; /* KILLED */
    case 12u: return 55; /* ERROR */
    case 13u: return 54; /* AUDIT_DISAGREEMENT */
    case 10u: return 53; /* UNSTABLE */
    case 9u:  return 52; /* TIMEOUT */
    case 11u: return 51; /* BUILD_ERROR */
    case 16u: return 50; /* UNEVALUATED */
    case 3u:  return 45; /* ASSERTION_GAP */
    case 15u: return 44; /* PROBED_SURVIVOR */
    case 4u:  return 43; /* SOURCE_SURVIVOR */
    case 5u:  return 42; /* UNTESTED_CHANGE */
    case 6u:  return 41; /* WEAKENED_TEST */
    case 2u:  return 40; /* INPUT_GAP */
    case 8u:  return 30; /* NON_VIABLE */
    case 7u:  return 20; /* UNREACHED */
    case 14u: return 10; /* IGNORED */
    default:  return 0;  /* not evaluated */
  }
}

/* True when `candidate` must replace `current` as the merged verdict (ties keep `current`) */
static inline bool tmt_copy_verdict_replaces(uint32_t current, uint32_t candidate) {
  return tmt_copy_verdict_rank(candidate) > tmt_copy_verdict_rank(current);
}

/* Before evaluation: may a baseline-unreached copy be dropped in favour of its siblings?
 * Only when the baseline "unreached" observation is trustworthy and the user did not ask
 * to re-verify unreached mutants; otherwise every copy is evaluated and merged afterwards. */
static inline bool tmt_copy_drop_unreached_allowed(bool shortcuts_allowed, bool verify_unreached) {
  return shortcuts_allowed && !verify_unreached;
}

/* Merged verdicts that are final and safe to persist in a checkpoint */
static inline bool tmt_copy_verdict_checkpointable(uint32_t verdict) {
  return verdict != 0u && verdict != 12u && verdict != 16u;
}

#endif
