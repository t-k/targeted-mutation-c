#ifndef TMT_MERGE_POLICY_H
#define TMT_MERGE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* Pure policy for "build copies": the same source mutant (same file, span and
 * replacement) compiled into several objects, e.g. one source linked into a
 * test binary and a CLI binary. Shared by campaign.c and test_core.c.
 *
 * A real source mutation changes every copy at once, so the copies are one
 * mutant and exactly one of them is evaluated. A probe switches a single copy,
 * which equals the source mutation only while no other copy runs:
 *   - no copy reached by the baseline   -> probe any copy (it reports unreached)
 *   - exactly one copy reached          -> probe that copy
 *   - several copies reached            -> rebuild the mutated source instead; a
 *     test that compares two binaries would otherwise "kill" a one-copy mutant
 *     that the source mutation survives
 * When the baseline's "unreached" cannot be trusted (unfinished fork children)
 * or the user asked to re-verify unreached mutants, the number of running
 * copies is unknown, so the source is rebuilt as well (fail-closed). */

#define TMT_COPY_PLAN_PROBE_FIRST   1
#define TMT_COPY_PLAN_PROBE_REACHED 2
#define TMT_COPY_PLAN_SOURCE_REPLAY 3

static inline int tmt_copy_plan(uint32_t reached_copies, bool reach_trusted, bool verify_unreached) {
  if (!reach_trusted || verify_unreached) return TMT_COPY_PLAN_SOURCE_REPLAY;
  if (reached_copies == 0u) return TMT_COPY_PLAN_PROBE_FIRST;
  if (reached_copies == 1u) return TMT_COPY_PLAN_PROBE_REACHED;
  return TMT_COPY_PLAN_SOURCE_REPLAY;
}

#endif
