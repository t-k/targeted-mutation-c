#ifndef TMT_TRACE_POLICY_H
#define TMT_TRACE_POLICY_H

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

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

#define TMT_PROGRESS_DEFAULT_INTERVAL_SEC 15.0
#define TMT_PROGRESS_FLAG_INTERVAL_SEC     5.0

/* Resolve periodic progress logging interval from TMT_PROGRESS_INTERVAL_SEC.
 * - NULL/empty/invalid/non-finite/negative/leading-whitespace -> default (5s with --progress, 15s otherwise)
 * - explicit "0" / "0.0" -> 0.0 (disabled)
 * - positive finite (including positive subnormal underflow) -> clamped to [0.05, 3600.0] seconds */
static inline double tmt_progress_resolve_interval_sec(const char *env_val,
                                                       bool explicit_progress) {
  double def = explicit_progress ? TMT_PROGRESS_FLAG_INTERVAL_SEC
                                 : TMT_PROGRESS_DEFAULT_INTERVAL_SEC;
  if (!env_val || !env_val[0] || (unsigned char)env_val[0] <= ' ' || env_val[0] == '-') {
    return def;
  }
  errno = 0;
  char *endp = NULL;
  double v = strtod(env_val, &endp);
  if (endp == env_val || *endp != '\0' || !isfinite(v) || signbit(v) || v < 0.0) return def;
  if (v == 0.0) {
    /* Distinguish explicit zero ("0"/"0.0") from positive underflow (e.g. "1e-9999", ERANGE) */
    if (errno == ERANGE) return 0.05;
    return 0.0;
  }
  if (v < 0.05) return 0.05;
  if (v > 3600.0) return 3600.0;
  return v;
}

/* Decide whether to emit a 1-line progress summary on stderr (TTY and non-TTY).
 * - Never emits when quiet, total == 0, or interval_sec <= 0.
 * - Emits periodically whenever since_last_sec >= interval_sec (including while
 *   completed == 0 during a long first trial).
 * - On completion (completed >= total), emits a final 100% summary if at least one
 *   periodic line was already emitted (or since_last_sec >= interval_sec), keeping
 *   short runs completely silent. */
static inline bool tmt_progress_should_emit(bool quiet,
                                            bool is_tty,
                                            size_t completed,
                                            size_t total,
                                            double since_last_sec,
                                            double interval_sec,
                                            uint64_t emitted_count) {
  (void)is_tty;
  if (quiet || total == 0 || interval_sec <= 0.0) return false;
  if (completed >= total) {
    return (emitted_count > 0) || (since_last_sec >= interval_sec);
  }
  return since_last_sec >= interval_sec;
}

#endif /* TMT_TRACE_POLICY_H */
