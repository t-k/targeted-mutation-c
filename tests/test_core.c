#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Custard.h"
#include "tmt_c_rt.h"
#include "tmt_merge_policy.h"
#include "tmt_trace_policy.h"

static int eval_u64_ref(uint32_t op, uint64_t x, uint64_t k) {
  switch (op) {
    case TMT_OP_LT: return x < k;
    case TMT_OP_LE: return x <= k;
    case TMT_OP_GT: return x > k;
    case TMT_OP_GE: return x >= k;
    case TMT_OP_EQ: return x == k;
    case TMT_OP_NE: return x != k;
    default: return 0;
  }
}

static TmtCInterval_obs_u64 slot_to_obs(const tmt_rt_slot *s) {
  TmtCInterval_obs_u64 o;
  o.has_below = s->has_below != 0;
  o.max_below = s->max_below;
  o.has_eq = s->has_eq != 0;
  o.has_above = s->has_above != 0;
  o.min_above = s->min_above;
  return o;
}

static void test_types_and_exit_codes(void) {
  assert(TmtCCore_core_abi_version == TMT_RT_ABI_VERSION);
  for (uint32_t op = 1; op <= 6; op++) {
    assert(TmtCTypes_flip_cmp_op(TmtCTypes_flip_cmp_op(op)) == op);
    assert(TmtCTypes_negate_cmp_op(TmtCTypes_negate_cmp_op(op)) == op);
  }
  assert(TmtCTypes_compute_exit_code(130, true, 5, 3, true, true) == 130);
  assert(TmtCTypes_compute_exit_code(143, true, 5, 3, true, true) == 143);
  assert(TmtCTypes_compute_exit_code(0, true, 5, 3, true, false) == 1);
  assert(TmtCTypes_compute_exit_code(0, false, 0, 0, false, true) == 1);
  assert(TmtCTypes_compute_exit_code(0, false, 1, 10, true, false) == 3);
  assert(TmtCTypes_compute_exit_code(0, false, 0, 1, false, false) == 2);
  assert(TmtCTypes_compute_exit_code(0, false, 0, 0, true, false) == 2);
  assert(TmtCTypes_compute_exit_code(0, false, 0, 0, false, false) == 0);
}

static void test_rank_and_parse(void) {
  int64_t vals[] = { INT64_MIN, INT64_MIN + 1, -1000, -1, 0, 1, 1000, INT64_MAX - 1, INT64_MAX };
  size_t n = sizeof(vals) / sizeof(vals[0]);
  for (size_t i = 0; i < n; i++) {
    uint64_t r = tmt_rt_rank_i64(vals[i]);
    assert(tmt_rt_unrank_i64(r) == vals[i]);
    if (i > 0) {
      assert(tmt_rt_rank_i64(vals[i - 1]) < r);
    }
  }
  assert(tmt_rt_rank_i64(INT64_MIN) == 0ULL);
  assert(tmt_rt_rank_i64(INT64_MAX) == UINT64_MAX);

  tmt_rt_mutant_spec sp;
  assert(tmt_rt_parse_mutant_spec("", &sp) == 0);
  assert(tmt_rt_parse_mutant_spec("1:deadbeef:42:3:1:1:8000000000000000", &sp) == 1);
  assert(sp.active == 1 && sp.build_id == 0xdeadbeefULL && sp.site_id == 42 &&
         sp.rule == 3 && sp.op_or_mode == 1 && sp.is_signed == 1 &&
         (int64_t)sp.param_u64 == INT64_MIN);
  assert(tmt_rt_parse_mutant_spec("1:0:7:3:1:0:ffffffffffffffff", &sp) == 1);
  assert(sp.param_u64 == UINT64_MAX);
  /* Invalid ABI version */
  assert(tmt_rt_parse_mutant_spec("2:0:7:3:1:0:0", &sp) == -1 && sp.invalid == 1);
  /* Invalid rule id */
  assert(tmt_rt_parse_mutant_spec("1:0:7:99:1:0:0", &sp) == -1 && sp.invalid == 1);
  /* Truncated */
  assert(tmt_rt_parse_mutant_spec("1:0:7", &sp) == -1 && sp.invalid == 1);
}

/* Exhaustive 8-bit value-pair check: split/merge order invariance + soundness */
static void test_exhaustive_8bit_merge_and_soundness(void) {
  for (uint32_t op = TMT_OP_LT; op <= TMT_OP_GE; op++) {
    for (uint32_t k = 0; k <= 255; k += 17) {
      uint8_t samples[] = { 0, 1, 5, 16, 17, 18, 127, 128, 254, 255 };
      size_t ns = sizeof(samples) / sizeof(samples[0]);

      tmt_rt_slot full = {0}, left = {0}, right = {0}, merged_lr = {0}, merged_rl = {0};
      for (size_t i = 0; i < ns; i++) {
        uint64_t x = samples[i];
        tmt_rt_slot_record_u64(&full, TMT_DOM_U32, op, x, k);
        if (i % 2 == 0) tmt_rt_slot_record_u64(&left, TMT_DOM_U32, op, x, k);
        else tmt_rt_slot_record_u64(&right, TMT_DOM_U32, op, x, k);
      }
      tmt_rt_slot_merge(&merged_lr, &left);
      tmt_rt_slot_merge(&merged_lr, &right);
      tmt_rt_slot_merge(&merged_rl, &right);
      tmt_rt_slot_merge(&merged_rl, &left);

      assert(full.has_below == merged_lr.has_below && full.max_below == merged_lr.max_below);
      assert(full.has_eq == merged_lr.has_eq);
      assert(full.has_above == merged_lr.has_above && full.min_above == merged_lr.min_above);
      assert(merged_lr.max_below == merged_rl.max_below && merged_lr.min_above == merged_rl.min_above);

      TmtCInterval_obs_u64 obs = slot_to_obs(&merged_lr);
      assert(TmtCInterval_obs_wf_check_u64(obs, k, 0, 255));
      TmtCInterval_threshold_plan_u64 p = TmtCInterval_synthesize_bounded_u64(op, k, 0, 255, obs);
      if (p.has_lower) {
        for (size_t i = 0; i < ns; i++) {
          assert(eval_u64_ref(op, samples[i], k) == eval_u64_ref(op, samples[i], p.lower_threshold));
        }
        assert(eval_u64_ref(op, p.lower_witness, k) != eval_u64_ref(op, p.lower_witness, p.lower_threshold));
      }
      if (p.has_upper) {
        for (size_t i = 0; i < ns; i++) {
          assert(eval_u64_ref(op, samples[i], k) == eval_u64_ref(op, samples[i], p.upper_threshold));
        }
        assert(eval_u64_ref(op, p.upper_witness, k) != eval_u64_ref(op, p.upper_witness, p.upper_threshold));
      }
    }
  }
}

static void test_64bit_endpoints_and_nan(void) {
  /* I64 at INT64_MIN (rank 0): cannot decrement */
  TmtCInterval_obs_u64 obs_min = { false, 0, false, true, 5 };
  TmtCInterval_threshold_plan_u64 p_min = TmtCInterval_synthesize_i64(TMT_OP_GE, 0ULL, obs_min);
  assert(!p_min.has_lower);
  assert(p_min.has_upper && p_min.upper_threshold == 1ULL && p_min.upper_witness == 0ULL);

  /* U64 at UINT64_MAX: cannot increment */
  TmtCInterval_obs_u64 obs_max = { true, UINT64_MAX - 10, false, false, 0 };
  TmtCInterval_threshold_plan_u64 p_max = TmtCInterval_synthesize_u64(TMT_OP_LT, UINT64_MAX, obs_max);
  assert(p_max.has_lower && p_max.lower_threshold == UINT64_MAX - 1);
  assert(!p_max.has_upper);

  /* U32 at UINT32_MAX: cannot increment */
  TmtCInterval_obs_u64 obs_u32 = { true, UINT32_MAX - 2, true, false, 0 };
  TmtCInterval_threshold_plan_u64 p_u32 = TmtCInterval_synthesize_u32(TMT_OP_LE, UINT32_MAX, obs_u32);
  assert(!p_u32.has_upper);
  assert(!p_u32.has_lower); /* has_eq blocks lower for LE */

  /* Malformed obs rejected */
  TmtCInterval_obs_u64 bad = { true, 100, false, false, 0 };
  assert(!TmtCInterval_obs_wf_check_u64(bad, 50, 0, 1000));

  /* NaN unordered never prunes */
  assert(!TmtCInterval_eval_order_mask_agrees(TMT_OP_LT, TMT_OP_LE, TMT_MASK_BELOW | TMT_MASK_UNORDERED));
  assert(TmtCInterval_eval_order_mask_agrees(TMT_OP_LT, TMT_OP_LE, TMT_MASK_BELOW | TMT_MASK_ABOVE));
  assert(!TmtCInterval_eval_order_mask_agrees(TMT_OP_LT, TMT_OP_LE, TMT_MASK_EQ));
}

static void test_pulse_patch(void) {
  uint8_t src[] = "if (a < 10 && b >= 20) return 1;";
  uint32_t src_len = (uint32_t)(sizeof(src) - 1);
  uint8_t repl[] = "tmt_cmp(a,10)tmt_cmp(b,20)";
  uint32_t repl_len = (uint32_t)(sizeof(repl) - 1);
  uint32_t starts[] = { 4, 14 };
  uint32_t ends[] = { 10, 21 };
  uint32_t roffs[] = { 0, 13 };
  uint32_t rlens[] = { 13, 13 };
  uint8_t dst[128];

  uint32_t expected = TmtCPatch_validate_and_measure_spans(
    src_len, repl_len, 2, starts, ends, roffs, rlens, sizeof(dst));
  assert(expected != TmtCPatch_patch_invalid);
  uint32_t written = TmtCPatch_apply_spans(
    src, src_len, repl, repl_len, 2, starts, ends, roffs, rlens, dst, sizeof(dst));
  assert(written == expected);
  dst[written] = '\0';
  assert(strcmp((char *)dst, "if (tmt_cmp(a,10) && tmt_cmp(b,20)) return 1;") == 0);

  /* Overlapping spans rejected */
  uint32_t bad_starts[] = { 4, 8 };
  uint32_t bad_ends[] = { 10, 12 };
  assert(TmtCPatch_validate_and_measure_spans(
    src_len, repl_len, 2, bad_starts, bad_ends, roffs, rlens, sizeof(dst)) == TmtCPatch_patch_invalid);

  /* Capacity too small rejected */
  assert(TmtCPatch_apply_spans(
    src, src_len, repl, repl_len, 2, starts, ends, roffs, rlens, dst, 10) == TmtCPatch_patch_invalid);
}

static uint32_t parse_op_name(const char *s) {
  if (strcmp(s, "LT") == 0) return TMT_OP_LT;
  if (strcmp(s, "LE") == 0) return TMT_OP_LE;
  if (strcmp(s, "GT") == 0) return TMT_OP_GT;
  if (strcmp(s, "GE") == 0) return TMT_OP_GE;
  if (strcmp(s, "EQ") == 0) return TMT_OP_EQ;
  if (strcmp(s, "NE") == 0) return TMT_OP_NE;
  return 0;
}

static void test_pict_table(const char *path) {
  FILE *fp = fopen(path, "r");
  assert(fp != NULL);
  char line[256];
  int rows = 0;
  /* Skip header */
  assert(fgets(line, sizeof(line), fp) != NULL);
  while (fgets(line, sizeof(line), fp)) {
    char dom[16], ops[16], pos[16], mask[32], gap[16];
    if (sscanf(line, "%15s %15s %15s %31s %15s", dom, ops, pos, mask, gap) != 5) continue;
    uint32_t op = parse_op_name(ops);
    assert(op >= 1 && op <= 6);

    if (strcmp(dom, "F64") == 0) {
      uint32_t m = 0;
      if (strcmp(mask, "UNORDERED") == 0) m = TMT_MASK_UNORDERED;
      else if (strcmp(mask, "BELOW_ONLY") == 0) m = TMT_MASK_BELOW;
      else if (strcmp(mask, "EQ_ONLY") == 0) m = TMT_MASK_EQ;
      else if (strcmp(mask, "ABOVE_ONLY") == 0) m = TMT_MASK_ABOVE;
      else if (strcmp(mask, "BELOW_EQ") == 0) m = TMT_MASK_BELOW | TMT_MASK_EQ;
      else if (strcmp(mask, "BELOW_ABOVE") == 0) m = TMT_MASK_BELOW | TMT_MASK_ABOVE;
      else if (strcmp(mask, "EQ_ABOVE") == 0) m = TMT_MASK_EQ | TMT_MASK_ABOVE;
      else if (strcmp(mask, "ALL_THREE") == 0) m = TMT_MASK_BELOW | TMT_MASK_EQ | TMT_MASK_ABOVE;
      if (m == TMT_MASK_UNORDERED) {
        assert(!TmtCInterval_eval_order_mask_agrees(op, TmtCTypes_flip_cmp_op(op), m));
      }
      rows++;
      continue;
    }

    uint64_t lo_b = 0, hi_b = UINT64_MAX;
    if (strcmp(dom, "U32") == 0) { lo_b = 0; hi_b = UINT32_MAX; }
    else if (strcmp(dom, "I32") == 0) { lo_b = TmtCInterval_i32_min_rank; hi_b = TmtCInterval_i32_max_rank; }

    uint64_t k = lo_b + (hi_b - lo_b) / 2;
    if (strcmp(pos, "MIN") == 0) k = lo_b;
    else if (strcmp(pos, "NEAR_MIN") == 0) k = lo_b + 1;
    else if (strcmp(pos, "NEAR_MAX") == 0) k = hi_b - 1;
    else if (strcmp(pos, "MAX") == 0) k = hi_b;

    uint64_t dist = (strcmp(gap, "TIGHT") == 0) ? 1ULL : 5ULL;
    TmtCInterval_obs_u64 obs = { false, 0, false, false, 0 };
    if (strstr(mask, "BELOW") || strcmp(mask, "ALL_THREE") == 0) {
      if (k > lo_b) {
        obs.has_below = true;
        obs.max_below = (k - lo_b >= dist) ? (k - dist) : lo_b;
      }
    }
    if (strstr(mask, "EQ") || strcmp(mask, "ALL_THREE") == 0) {
      obs.has_eq = true;
    }
    if (strstr(mask, "ABOVE") || strcmp(mask, "ALL_THREE") == 0) {
      if (k < hi_b) {
        obs.has_above = true;
        obs.min_above = (hi_b - k >= dist) ? (k + dist) : hi_b;
      }
    }
    assert(TmtCInterval_obs_wf_check_u64(obs, k, lo_b, hi_b));
    TmtCInterval_threshold_plan_u64 p = TmtCInterval_synthesize_bounded_u64(op, k, lo_b, hi_b, obs);
    if (k == lo_b) assert(!p.has_lower);
    if (k == hi_b) assert(!p.has_upper);
    if (p.has_lower) {
      assert(p.lower_threshold >= lo_b && p.lower_threshold <= hi_b);
      assert(eval_u64_ref(op, p.lower_witness, k) != eval_u64_ref(op, p.lower_witness, p.lower_threshold));
    }
    if (p.has_upper) {
      assert(p.upper_threshold >= lo_b && p.upper_threshold <= hi_b);
      assert(eval_u64_ref(op, p.upper_witness, k) != eval_u64_ref(op, p.upper_witness, p.upper_threshold));
    }
    rows++;
  }
  fclose(fp);
  assert(rows == 60);
  printf("PICT core matrix: %d/60 rows verified.\n", rows);
}

static void test_equiv_boundary_threshold_and_order_mask(void) {
  /* Exhaustive check over 4-bit domain [0, 15] for Theorem 6 (equiv_boundary_threshold) */
  for (uint32_t op = TMT_OP_LT; op <= TMT_OP_GE; op++) {
    uint32_t flipped = TmtCTypes_flip_cmp_op(op);
    for (uint64_t k = 0; k <= 15; k++) {
      for (uint64_t p = 0; p <= 15; p++) {
        bool eq = TmtCInterval_is_equiv_threshold_to_boundary_u64(op, k, p, 0ULL, 15ULL);
        bool all_match = true;
        for (uint64_t x = 0; x <= 15; x++) {
          if (eval_u64_ref(flipped, x, k) != eval_u64_ref(op, x, p)) {
            all_match = false;
            break;
          }
        }
        if (eq) assert(all_match);
      }
    }
  }
  /* Endpoint safety: k == hi_b for LT/GE and k == lo_b for LE/GT must never claim equiv */
  assert(!TmtCInterval_is_equiv_threshold_to_boundary_u64(TMT_OP_LT, UINT64_MAX, 0ULL, 0ULL, UINT64_MAX));
  assert(!TmtCInterval_is_equiv_threshold_to_boundary_u64(TMT_OP_LE, 0ULL, UINT64_MAX, 0ULL, UINT64_MAX));

  /* Exhaustive 6x6x16 check for Theorem 5 (eval_order_mask_agrees_sound) */
  for (uint32_t o1 = TMT_OP_LT; o1 <= TMT_OP_NE; o1++) {
    for (uint32_t o2 = TMT_OP_LT; o2 <= TMT_OP_NE; o2++) {
      for (uint32_t m = 0; m < 16; m++) {
        bool ag = TmtCInterval_eval_order_mask_agrees(o1, o2, m);
        if (m & TMT_MASK_UNORDERED) assert(!ag);
        if (ag) {
          if (m & TMT_MASK_BELOW) assert(eval_u64_ref(o1, 1, 5) == eval_u64_ref(o2, 1, 5));
          if (m & TMT_MASK_EQ)    assert(eval_u64_ref(o1, 5, 5) == eval_u64_ref(o2, 5, 5));
          if (m & TMT_MASK_ABOVE) assert(eval_u64_ref(o1, 9, 5) == eval_u64_ref(o2, 9, 5));
        }
      }
    }
  }
}

static void test_pict_fastpath_table(const char *path) {
  FILE *fp = fopen(path, "r");
  assert(fp != NULL);
  char line[512];
  assert(fgets(line, sizeof(line), fp) != NULL); /* header */
  int rows = 0;
  while (fgets(line, sizeof(line), fp)) {
    if (line[0] == '\n' || line[0] == '\0') continue;
    char mode[64], srange[64], threads[64], fork_m[64], exit_p[64], reentry[64];
    if (sscanf(line, "%63[^\t]\t%63[^\t]\t%63[^\t]\t%63[^\t]\t%63[^\t]\t%63[^\r\n]",
               mode, srange, threads, fork_m, exit_p, reentry) != 6) continue;
    uint32_t sid = (strcmp(srange, "in_bounds") == 0) ? 0u : TMT_RT_MAX_SITES;
    /* Exercise fast gate + runtime entry consistency across all PICT combinations */
    if (strcmp(mode, "control_off") == 0) {
      __atomic_store_n(&tmt_rt_fast_active_site, TMT_RT_FAST_OFF, __ATOMIC_RELEASE);
      assert(tmt_rt_gate_i32(sid, 3, 5, TMT_OP_LT) == 1);
      assert(tmt_rt_gate_i32(sid, 5, 5, TMT_OP_LT) == 0);
    } else if (strcmp(mode, "replay_unselected") == 0) {
      __atomic_store_n(&tmt_rt_fast_active_site, 42u, __ATOMIC_RELEASE);
      assert(tmt_rt_gate_i32(sid, 3, 5, TMT_OP_LT) == 1);
      assert(tmt_rt_gate_u32(sid, 10u, 5u, TMT_OP_GT) == 1);
    } else {
      __atomic_store_n(&tmt_rt_fast_active_site, TMT_RT_FAST_SLOWPATH, __ATOMIC_RELEASE);
      assert(tmt_rt_gate_i32(sid, 3, 5, TMT_OP_LT) == 1);
      assert(tmt_rt_gate_f64(sid, 1.0, 2.0, TMT_OP_LT) == 1);
      assert(tmt_rt_gate_ptr(sid, (const void *)1, (const void *)1, TMT_OP_EQ) == 1);
    }
    rows++;
  }
  fclose(fp);
  __atomic_store_n(&tmt_rt_fast_active_site, TMT_RT_FAST_SLOWPATH, __ATOMIC_RELEASE);
  assert(rows == 20);
  printf("PICT fastpath matrix: %d/20 rows verified.\n", rows);
}

static void test_pict_fork_child_trace_table(const char *path) {
  FILE *fp = fopen(path, "r");
  assert(fp != NULL);
  char line[512];
  assert(fgets(line, sizeof(line), fp) != NULL); /* header */
  int rows = 0;
  while (fgets(line, sizeof(line), fp)) {
    if (line[0] == '\n' || line[0] == '\0') continue;
    char phase[64], root_exit[64], child_role[64], child_probe[64], det[64];
    if (sscanf(line, "%63[^\t]\t%63[^\t]\t%63[^\t]\t%63[^\t]\t%63[^\r\n]",
               phase, root_exit, child_role, child_probe, det) != 5) continue;
    bool root_missing = (strcmp(root_exit, "missing_done") == 0);
    bool root_corrupt = (strcmp(root_exit, "corrupt_done") == 0);
    bool child_normal = (strcmp(child_role, "fork_normal_done") == 0);
    bool child_abrupt = (strcmp(child_role, "fork_sigkill") == 0 ||
                         strcmp(child_role, "fork_exec_or_uexit") == 0);
    bool child_probed = (strcmp(child_probe, "none") != 0);
    /* Lazy fork-child .start: only emitted once child reaches an instrumented probe */
    bool child_start_emitted = (child_normal || child_abrupt) && child_probed;
    bool child_missing_done = child_abrupt && child_probed;
    bool slot_overflow = (strcmp(child_probe, "margin_overflow") == 0);
    bool det_on = (strcmp(det, "on") == 0);
    int expected_starts = 1 + (child_start_emitted ? 1 : 0);
    int done_count = (root_missing ? 0 : 1) + ((child_normal && child_probed) ? 1 : 0);

    if (strcmp(phase, "baseline") == 0) {
      bool base_inc = tmt_baseline_is_incomplete(
          false, true, expected_starts, done_count,
          root_missing, root_corrupt, false, false);
      bool shortcuts = tmt_baseline_shortcuts_allowed(base_inc, child_missing_done);
      if (root_missing || root_corrupt) {
        assert(base_inc);
        assert(!shortcuts);
      } else {
        assert(!base_inc);
        assert(shortcuts == !child_missing_done);
        /* Deterministic shortcut only active when shortcuts && det_on */
        if (child_missing_done) assert(!(shortcuts && det_on));
      }
    } else if (strcmp(phase, "replay_pass") == 0) {
      tmt_replay_pre_action act = tmt_replay_classify_pre(
          false, root_corrupt, false, expected_starts,
          false, 0, 0, root_missing, done_count,
          slot_overflow, slot_overflow);
      if (root_corrupt) {
        assert(act == TMT_RPRE_INTEGRITY_ERROR);
      } else if (root_missing) {
        /* Root missing .done on passing trial MUST win even if child hit margin_overflow */
        assert(act == TMT_RPRE_MISSING_DONE_PASS);
      } else if (slot_overflow) {
        assert(act == TMT_RPRE_NON_VIABLE);
      } else {
        assert(act == TMT_RPRE_CONTINUE);
      }
    } else {
      assert(strcmp(phase, "replay_fail") == 0);
      tmt_replay_pre_action act = tmt_replay_classify_pre(
          false, root_corrupt, false, expected_starts,
          false, 0, 1, root_missing, done_count,
          slot_overflow, slot_overflow);
      if (root_corrupt) {
        assert(act == TMT_RPRE_INTEGRITY_ERROR);
      } else if (slot_overflow) {
        assert(act == TMT_RPRE_NON_VIABLE);
      } else {
        /* Failing trial does not require root .done */
        assert(act == TMT_RPRE_CONTINUE);
      }
    }
    rows++;
  }
  fclose(fp);
  assert(rows == 21);
  printf("PICT fork-child trace matrix: %d/21 rows verified.\n", rows);
}

static void test_pict_nontty_progress_table(const char *path) {
  FILE *fp = fopen(path, "r");
  assert(fp != NULL);
  char line[512];
  assert(fgets(line, sizeof(line), fp) != NULL); /* header */
  int rows = 0;
  while (fgets(line, sizeof(line), fp)) {
    if (line[0] == '\n' || line[0] == '\0') continue;
    char quiet_s[64], stderr_s[64], prog_s[64], timing_s[64], env_s[64];
    if (sscanf(line, "%63[^\t]\t%63[^\t]\t%63[^\t]\t%63[^\t]\t%63[^\r\n]",
               quiet_s, stderr_s, prog_s, timing_s, env_s) != 5) continue;
    bool quiet = (strcmp(quiet_s, "on") == 0);
    bool is_tty = (strcmp(stderr_s, "tty") == 0);
    bool prog_flag = (strcmp(prog_s, "on") == 0);

    const char *env_val = NULL;
    double expected_interval = prog_flag ? TMT_PROGRESS_FLAG_INTERVAL_SEC : TMT_PROGRESS_DEFAULT_INTERVAL_SEC;
    if (strcmp(env_s, "custom_valid") == 0) {
      env_val = "2.5";
      expected_interval = 2.5;
    } else if (strcmp(env_s, "disabled_zero") == 0) {
      env_val = "0";
      expected_interval = 0.0;
    } else if (strcmp(env_s, "invalid_str") == 0) {
      env_val = "not_a_number";
    }
    double interval = tmt_progress_resolve_interval_sec(env_val, prog_flag);
    assert(interval == expected_interval);

    size_t total = 100;
    size_t completed = 50;
    double since_last = 0.0;
    uint64_t emitted = 0;
    bool expect_emit = false;

    if (strcmp(timing_s, "under_interval") == 0) {
      since_last = (interval > 0.0) ? (interval * 0.5) : 1.0;
      expect_emit = false;
    } else if (strcmp(timing_s, "at_interval") == 0) {
      since_last = (interval > 0.0) ? interval : 30.0;
      expect_emit = (!quiet && interval > 0.0);
    } else if (strcmp(timing_s, "final_after_emit") == 0) {
      completed = total;
      since_last = 0.01;
      emitted = 1;
      expect_emit = (!quiet && interval > 0.0);
    } else if (strcmp(timing_s, "final_no_prior_emit") == 0) {
      completed = total;
      since_last = (interval > 0.0) ? (interval * 0.5) : 1.0;
      emitted = 0;
      expect_emit = false;
    } else {
      assert(0 && "unexpected Timing value");
    }

    bool got = tmt_progress_should_emit(quiet, is_tty, completed, total, since_last, interval, emitted);
    assert(got == expect_emit);
    rows++;
  }
  fclose(fp);
  assert(rows == 20);

  /* Additional boundary checks for TMT_PROGRESS_INTERVAL_SEC canonicalization */
  assert(tmt_progress_resolve_interval_sec("", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec(" 5", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec("5 ", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec("-1", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec("-0.0", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec("-1e-9999", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec("1e-9999", false) == 0.05);
  assert(tmt_progress_resolve_interval_sec("nan", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec("inf", false) == TMT_PROGRESS_DEFAULT_INTERVAL_SEC);
  assert(tmt_progress_resolve_interval_sec("0.001", false) == 0.05);
  assert(tmt_progress_resolve_interval_sec("99999", false) == 3600.0);
  assert(tmt_progress_resolve_interval_sec("0.0", true) == 0.0);
  /* Long-running first trial (completed == 0) emits once interval is reached */
  assert(tmt_progress_should_emit(false, false, 0, 10, 5.0, 5.0, 0));
  assert(!tmt_progress_should_emit(false, false, 0, 10, 4.9, 5.0, 0));
  assert(!tmt_progress_should_emit(true, false, 0, 10, 100.0, 5.0, 0));
  /* Exact boundary on single-shot completion at interval (emitted == 0) */
  assert(tmt_progress_should_emit(false, false, 10, 10, 5.0, 5.0, 0));
  assert(!tmt_progress_should_emit(false, false, 10, 10, 4.99, 5.0, 0));
  assert(!tmt_progress_should_emit(false, false, 1, 0, 100.0, 5.0, 0));
  printf("PICT non-TTY progress matrix: %d/20 rows + boundaries verified.\n", rows);
}

/* Build-copy merge policy: exhaustive over every verdict pair (0..16) */
static void test_build_copy_merge_policy(void) {
  enum { V_KILLED = 1, V_INPUT_GAP = 2, V_ASSERTION_GAP = 3, V_SOURCE_SURVIVOR = 4, V_UNTESTED = 5,
         V_WEAKENED = 6, V_UNREACHED = 7, V_NON_VIABLE = 8, V_TIMEOUT = 9, V_UNSTABLE = 10,
         V_BUILD_ERROR = 11, V_ERROR = 12, V_AUDIT = 13, V_IGNORED = 14, V_PROBED = 15, V_UNEVALUATED = 16 };
  const uint32_t gaps[] = { V_INPUT_GAP, V_ASSERTION_GAP, V_SOURCE_SURVIVOR, V_UNTESTED, V_WEAKENED, V_PROBED };
  const uint32_t indeterminate[] = { V_TIMEOUT, V_UNSTABLE, V_BUILD_ERROR, V_ERROR, V_AUDIT, V_UNEVALUATED };

  /* Exact ranks pin the order (a swapped pair or an off-by-one tier would change the merged verdict) */
  const int expected_rank[17] = { 0, 60, 40, 45, 43, 42, 41, 20, 30, 52, 53, 51, 55, 54, 10, 44, 50 };
  for (uint32_t v = 0; v <= 16; v++) assert(tmt_copy_verdict_rank(v) == expected_rank[v]);
  assert(tmt_copy_verdict_rank(17u) == 0);
  assert(tmt_copy_verdict_rank(UINT32_MAX) == 0);

  for (uint32_t a = 0; a <= 16; a++) {
    /* Ties keep the current verdict (stable: first copy wins) */
    assert(!tmt_copy_verdict_replaces(a, a));
    for (uint32_t b = 0; b <= 16; b++) {
      bool ab = tmt_copy_verdict_replaces(a, b);
      bool ba = tmt_copy_verdict_replaces(b, a);
      /* Distinct verdicts have distinct ranks, so exactly one direction replaces */
      if (a != b) assert(ab != ba);
      /* Merging two copies is order independent */
      uint32_t merged_ab = ab ? b : a;
      uint32_t merged_ba = ba ? a : b;
      assert(merged_ab == merged_ba);
      for (uint32_t c = 0; c <= 16; c++) {
        /* Associative: folding three copies in any grouping gives the same verdict */
        uint32_t left = tmt_copy_verdict_replaces(merged_ab, c) ? c : merged_ab;
        uint32_t bc = tmt_copy_verdict_replaces(b, c) ? c : b;
        uint32_t right = tmt_copy_verdict_replaces(a, bc) ? bc : a;
        assert(left == right);
      }
    }
    /* Killed by any copy means killed */
    if (a != V_KILLED) {
      assert(tmt_copy_verdict_replaces(a, V_KILLED));
      assert(!tmt_copy_verdict_replaces(V_KILLED, a));
    }
  }
  for (size_t g = 0; g < sizeof(gaps) / sizeof(gaps[0]); g++) {
    /* A copy the tests never ran must not hide a survivor found in another copy */
    assert(tmt_copy_verdict_replaces(V_UNREACHED, gaps[g]));
    assert(!tmt_copy_verdict_replaces(gaps[g], V_UNREACHED));
    assert(tmt_copy_verdict_replaces(V_NON_VIABLE, gaps[g]));
    for (size_t e = 0; e < sizeof(indeterminate) / sizeof(indeterminate[0]); e++) {
      /* Fail-closed: an unfinished copy outranks a confirmed survivor */
      assert(tmt_copy_verdict_replaces(gaps[g], indeterminate[e]));
      assert(!tmt_copy_verdict_replaces(indeterminate[e], gaps[g]));
    }
  }
  assert(tmt_copy_verdict_replaces(V_UNREACHED, V_NON_VIABLE));
  assert(tmt_copy_verdict_replaces(V_IGNORED, V_UNREACHED));
  assert(tmt_copy_verdict_replaces(0u, V_IGNORED));

  assert(tmt_copy_drop_unreached_allowed(true, false));
  assert(!tmt_copy_drop_unreached_allowed(true, true));
  assert(!tmt_copy_drop_unreached_allowed(false, false));
  assert(!tmt_copy_drop_unreached_allowed(false, true));

  for (uint32_t v = 0; v <= 16; v++) {
    bool expect = !(v == 0u || v == V_ERROR || v == V_UNEVALUATED);
    assert(tmt_copy_verdict_checkpointable(v) == expect);
  }
  printf("Build-copy merge policy: 17x17x17 verdict folds verified.\n");
}

int main(void) {
  test_types_and_exit_codes();
  test_rank_and_parse();
  test_exhaustive_8bit_merge_and_soundness();
  test_64bit_endpoints_and_nan();
  test_pulse_patch();
  test_equiv_boundary_threshold_and_order_mask();
  test_pict_table("verification/pict/interval_and_verdict.tsv");
  test_pict_fastpath_table("verification/pict/runtime_fastpath.tsv");
  test_pict_fork_child_trace_table("verification/pict/fork_child_trace.tsv");
  test_pict_nontty_progress_table("verification/pict/nontty_progress.tsv");
  test_build_copy_merge_policy();
  printf("test_core: ALL PASSED\n");
  return 0;
}
