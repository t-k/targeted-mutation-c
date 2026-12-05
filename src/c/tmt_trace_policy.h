#ifndef TMT_TRACE_POLICY_H
#define TMT_TRACE_POLICY_H

#include <stdbool.h>

/* Pure trace completeness and replay-trial pre-classification policy shared
 * between campaign.c and test_core.c (PICT fork-child matrix verification). */

typedef enum {
  TMT_RPRE_CONTINUE = 0,
  TMT_RPRE_INTEGRITY_ERROR = 1,
  TMT_RPRE_MISSING_DONE_PASS = 2,
  TMT_RPRE_NON_VIABLE = 3
} tmt_replay_pre_action;

static inline bool tmt_baseline_is_incomplete(bool is_source_only,
                                              bool has_probe_sites,
                                              int expected_build_starts,
                                              int done_count,
                                              bool any_missing_root_done,
                                              bool any_corrupt_done,
                                              bool any_error_marker,
                                              bool any_overflow_or_reentrant) {
  if (!is_source_only && has_probe_sites &&
      (expected_build_starts == 0 || done_count == 0)) {
    return true;
  }
  return any_missing_root_done || any_corrupt_done ||
         any_error_marker || any_overflow_or_reentrant;
}

static inline bool tmt_baseline_shortcuts_allowed(bool baseline_incomplete,
                                                  bool any_missing_fork_done) {
  return !baseline_incomplete && !any_missing_fork_done;
}

/* Pre-classification for a single replay trial:
 * 1. Any trace integrity error (error marker, corrupt .done/event, overflow/reentrant, no build start) -> ERROR
 * 2. Passing trial (exit 0, not timed out, no signal) with missing root .done or done_count == 0 -> ERROR
 *    (MUST precede NON_VIABLE so child overflow event cannot mask missing root .done)
 * 3. CMP_MARGIN endpoint overflow -> NON_VIABLE
 * 4. Otherwise continue to timeout / non-zero / passing verdict classification. */
static inline tmt_replay_pre_action tmt_replay_classify_pre(
    bool any_error_marker,
    bool any_corrupt_done,
    bool any_overflow_or_reentrant,
    int expected_build_starts,
    bool timed_out,
    int term_sig,
    int exit_code,
    bool any_missing_root_done,
    int done_count,
    bool slot_overflow,
    bool is_margin_rule) {
  if (any_error_marker || any_corrupt_done || any_overflow_or_reentrant ||
      expected_build_starts == 0) {
    return TMT_RPRE_INTEGRITY_ERROR;
  }
  if (!timed_out && term_sig == 0 && exit_code == 0 &&
      (any_missing_root_done || done_count == 0)) {
    return TMT_RPRE_MISSING_DONE_PASS;
  }
  if (slot_overflow && is_margin_rule) {
    return TMT_RPRE_NON_VIABLE;
  }
  return TMT_RPRE_CONTINUE;
}

#endif /* TMT_TRACE_POLICY_H */
