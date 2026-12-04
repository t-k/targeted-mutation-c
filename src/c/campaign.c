#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct trace_summary_s {
  tmt_rt_slot *slots; /* TMT_RT_MAX_SITES */
  int start_count;
  int expected_build_starts;
  int done_count;
  bool any_missing_done;
  bool any_corrupt_done;
  bool any_error_marker;
  bool any_overflow_or_reentrant;
  bool any_reached_event;
  bool any_diverged_event;
} trace_summary;

static void trace_summary_init(trace_summary *ts) {
  memset(ts, 0, sizeof(*ts));
  ts->slots = (tmt_rt_slot *)calloc(TMT_RT_MAX_SITES, sizeof(tmt_rt_slot));
}

static void trace_summary_free(trace_summary *ts) {
  free(ts->slots);
  memset(ts, 0, sizeof(*ts));
}

static void rm_rf_dir(const char *dir) {
  struct stat dst;
  /* Refuse to traverse or delete symlinks or non-directories */
  if (lstat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode)) return;
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    char p[1280];
    int pn = snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
    if (pn <= 0 || (size_t)pn >= sizeof(p)) continue;
    struct stat st;
    if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) rm_rf_dir(p);
    else unlink(p);
  }
  closedir(d);
  rmdir(dir);
}

/* Parse a single .done file, verify HDR, build_id, FNV-1a checksum, no trailing bytes, and merge via PAL kernel */
static bool parse_and_merge_done(const char *path, uint64_t expected_build_id, trace_summary *ts) {
  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) return false;

  uint64_t hash = 14695981039346656037ULL;
  uint64_t count_seen = 0;
  bool got_hdr = false;
  bool got_end = false;
  bool ok = true;

  char *line = buf;
  while (line && *line) {
    char *nl = strchr(line, '\n');
    size_t lbytes = nl ? (size_t)(nl - line + 1) : strlen(line);
    if (got_end) {
      /* Trailing data after END is corruption */
      ok = false;
      break;
    }
    if (strncmp(line, "END\t", 4) == 0) {
      unsigned long long cnt = 0, hhex = 0, ovf = 0, reent = 0;
      unsigned sf = 0;
      if (sscanf(line + 4, "%llu\t%llx\t%llu\t%llu\t%u", &cnt, &hhex, &ovf, &reent, &sf) == 5) {
        got_end = true;
        if (cnt != count_seen || hhex != hash) ok = false;
        if (ovf > 0 || reent > 0 || sf > 0) ts->any_overflow_or_reentrant = true;
      } else {
        ok = false;
      }
      line = nl ? nl + 1 : NULL;
      continue;
    }

    /* Update checksum over raw line including '\n' */
    for (size_t i = 0; i < lbytes; i++) {
      hash ^= (uint64_t)(unsigned char)line[i];
      hash *= 1099511628211ULL;
    }

    if (strncmp(line, "HDR\t", 4) == 0) {
      unsigned abi = 0, inv = 0;
      unsigned long long bid = 0;
      if (sscanf(line + 4, "%u\t%llx\t%u", &abi, &bid, &inv) != 3 ||
          abi != TMT_RT_ABI_VERSION || inv != 0 ||
          (expected_build_id != 0 && bid != expected_build_id)) {
        ok = false;
      } else {
        got_hdr = true;
      }
    } else if (strncmp(line, "S\t", 2) == 0) {
      unsigned sid = 0, dom = 0, op = 0, mask = 0, hb = 0, he = 0, ha = 0, rc = 0, ovh = 0, rch = 0, div = 0;
      unsigned long long cnt = 0, mb = 0, ma = 0, lr = 0;
      if (sscanf(line + 2, "%u\t%u\t%u\t%llu\t%u\t%u\t%llx\t%u\t%u\t%llx\t%u\t%llx\t%u\t%u\t%u",
                 &sid, &dom, &op, &cnt, &mask, &hb, &mb, &he, &ha, &ma, &rc, &lr, &ovh, &rch, &div) == 15) {
        if (sid >= TMT_RT_MAX_SITES) {
          ok = false;
        } else {
          tmt_rt_slot s;
          memset(&s, 0, sizeof(s));
          s.dom = dom;
          s.op = op;
          s.count = cnt;
          s.order_mask = mask;
          s.has_below = (uint8_t)hb;
          s.max_below = mb;
          s.has_eq = (uint8_t)he;
          s.has_above = (uint8_t)ha;
          s.min_above = ma;
          s.rhs_init = (cnt > 0) ? 1 : 0;
          s.rhs_const = (uint8_t)rc;
          s.last_rhs = lr;
          s.overflow_hit = (uint8_t)ovh;
          s.reached = (uint8_t)rch;
          s.diverged = (uint8_t)div;

          /* Verify decoded observation against F*-extracted obs_wf predicate */
          if (s.rhs_const && (dom >= TMT_DOM_I32 && dom <= TMT_DOM_U64)) {
            uint64_t lo_b = 0, hi_b = UINT64_MAX;
            if (dom == TMT_DOM_U32) { lo_b = 0; hi_b = UINT32_MAX; }
            else if (dom == TMT_DOM_I32) { lo_b = TmtCInterval_i32_min_rank; hi_b = TmtCInterval_i32_max_rank; }
            TmtCInterval_obs_u64 fobs = { s.has_below != 0, s.max_below, s.has_eq != 0, s.has_above != 0, s.min_above };
            if (!TmtCInterval_obs_wf_check_u64(fobs, s.last_rhs, lo_b, hi_b)) {
              ok = false;
            }
          }
          tmt_rt_slot_merge(&ts->slots[sid], &s);
          count_seen++;
        }
      } else {
        ok = false;
      }
    } else {
      ok = false;
    }
    line = nl ? nl + 1 : NULL;
  }

  free(buf);
  return got_hdr && got_end && ok;
}

static bool verify_event_bytes(const char *path, const char expected[2]) {
  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) return false;
  bool ok = (len == 2 && buf[0] == expected[0] && buf[1] == expected[1]);
  free(buf);
  return ok;
}

static void collect_trace_dir(const char *tdir, uint64_t expected_build_id,
                              const char *stderr_tail, trace_summary *ts) {
  if (stderr_tail && strstr(stderr_tail, "[TMT_RT_ERR]") != NULL) {
    ts->any_error_marker = true;
  }
  DIR *d = opendir(tdir);
  if (!d) return;

  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    const char *name = de->d_name;
    size_t nl = strlen(name);
    if (nl > 5 && strcmp(name + nl - 5, ".fail") == 0) {
      ts->any_error_marker = true;
    } else if (strncmp(name, "mod-", 4) == 0 && nl > 10 && strcmp(name + nl - 6, ".start") == 0) {
      ts->start_count++;
      char spath[1280];
      snprintf(spath, sizeof(spath), "%s/%s", tdir, name);
      size_t slen = 0;
      char *sbuf = tmt_read_file(spath, &slen);
      bool matches_build = false;
      if (sbuf) {
        char expect_str[64];
        snprintf(expect_str, sizeof(expect_str), "BUILD %016" PRIx64, expected_build_id);
        if (expected_build_id == 0 || strstr(sbuf, expect_str) != NULL) {
          matches_build = true;
          ts->expected_build_starts++;
        }
        free(sbuf);
      }

      /* Extract load instance id <pid>-<addr>-<seq> */
      char inst[128];
      size_t ilen = nl - 4 - 6;
      if (ilen >= sizeof(inst)) ilen = sizeof(inst) - 1;
      memcpy(inst, name + 4, ilen);
      inst[ilen] = '\0';

      /* Check matching .done file (only merge when .start matches expected build_id) */
      if (matches_build) {
        char dpath[1280];
        snprintf(dpath, sizeof(dpath), "%s/mod-%s.done", tdir, inst);
        struct stat st;
        if (stat(dpath, &st) == 0) {
          ts->done_count++;
          if (!parse_and_merge_done(dpath, expected_build_id, ts)) {
            ts->any_corrupt_done = true;
          }
        } else {
          ts->any_missing_done = true;
        }

        char rpath[1280], dvpath[1280];
        snprintf(rpath, sizeof(rpath), "%s/ev-%s.reached", tdir, inst);
        snprintf(dvpath, sizeof(dvpath), "%s/ev-%s.diverged", tdir, inst);
        if (verify_event_bytes(rpath, "R\n")) ts->any_reached_event = true;
        if (verify_event_bytes(dvpath, "D\n")) ts->any_diverged_event = true;
      }
    }
  }
  closedir(d);
}

/* Load finalized link-time manifests from <workdir>/manifests/ */
static int load_manifests(const char *workdir, uint64_t *out_build_id,
                          tmt_site_list *out_sites, bool *out_mismatch) {
  char mdir[1024];
  snprintf(mdir, sizeof(mdir), "%s/manifests", workdir);
  DIR *d = opendir(mdir);
  if (!d) return -1;

  *out_build_id = 0;
  *out_mismatch = false;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    size_t nl = strlen(de->d_name);
    if (nl < 5 || strcmp(de->d_name + nl - 4, ".tsv") != 0) continue;
    char mpath[1280];
    snprintf(mpath, sizeof(mpath), "%s/%s", mdir, de->d_name);
    size_t len = 0;
    char *buf = tmt_read_file(mpath, &len);
    if (!buf) continue;
    char *line = buf;
    while (line && *line) {
      char *eol = strchr(line, '\n');
      if (eol) *eol = '\0';
      if (strncmp(line, "MANIFEST\t", 9) == 0) {
        unsigned long long bid = 0;
        if (sscanf(line + 9, "%llx", &bid) == 1 && bid != 0) *out_build_id = bid;
      } else if (strncmp(line, "MISMATCH\t", 9) == 0) {
        *out_mismatch = true;
      } else if (strncmp(line, "SITE\t", 5) == 0) {
        tmt_site s;
        memset(&s, 0, sizeof(s));
        unsigned sid, rule, dom, op, so, eo, oso, oeo, lso, leo, rso, reo, ln, cl, occ, pe, rc, isu;
        unsigned long long rconst = 0;
        char file[512] = {0}, fn[128] = {0}, expr[256] = {0}, ign[128] = {0};
        int n = sscanf(line + 5,
          "%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llx\t%511[^\t]\t%127[^\t]\t%255[^\t]\t%127[^\n]",
          &sid, &rule, &dom, &op, &so, &eo, &oso, &oeo, &lso, &leo, &rso, &reo, &ln, &cl, &occ,
          &pe, &rc, &isu, &rconst, file, fn, expr, ign);
        if (n >= 22) {
          s.site_id = sid;
          s.rule = rule;
          s.dom = dom;
          s.op = op;
          s.start_off = so; s.end_off = eo;
          s.op_start_off = oso; s.op_end_off = oeo;
          s.lhs_start_off = lso; s.lhs_end_off = leo;
          s.rhs_start_off = rso; s.rhs_end_off = reo;
          s.line = ln; s.col = cl; s.occurrence = occ;
          s.probe_eligible = (uint8_t)pe;
          s.rhs_is_const = (uint8_t)rc;
          s.is_unsigned = (uint8_t)isu;
          s.rhs_const_u64 = rconst;
          snprintf(s.file, sizeof(s.file), "%s", file);
          snprintf(s.enclosing_fn, sizeof(s.enclosing_fn), "%s", fn);
          snprintf(s.expr_text, sizeof(s.expr_text), "%s", expr);
          if (n >= 23 && strcmp(ign, "-") != 0) {
            s.ignored = 1;
            snprintf(s.ignore_reason, sizeof(s.ignore_reason), "%s", ign);
          }
          /* Deduplicate by site_id across multiple manifests */
          bool dup = false;
          for (size_t k = 0; k < out_sites->count; k++) {
            if (out_sites->items[k].site_id == s.site_id) { dup = true; break; }
          }
          if (!dup) tmt_site_list_push(out_sites, &s);
        }
      }
      line = eol ? eol + 1 : NULL;
    }
    free(buf);
  }
  closedir(d);
  return 0;
}

static bool rule_filtered(const tmt_config *cfg, uint32_t rule) {
  const char *rn = tmt_rule_name(rule);
  if (cfg->only_rule_count > 0) {
    bool ok = false;
    for (int i = 0; i < cfg->only_rule_count; i++) {
      if (strcmp(cfg->only_rules[i], rn) == 0) { ok = true; break; }
    }
    if (!ok) return true;
  }
  for (int i = 0; i < cfg->exclude_rule_count; i++) {
    if (strcmp(cfg->exclude_rules[i], rn) == 0) return true;
  }
  return false;
}

static void format_val_from_rank(uint32_t dom, uint64_t rank, char *out, size_t cap) {
  if (dom == TMT_DOM_I32 || dom == TMT_DOM_I64) {
    snprintf(out, cap, "%" PRId64, tmt_rt_unrank_i64(rank));
  } else {
    snprintf(out, cap, "%" PRIu64, rank);
  }
}

/* Locate our own executable directory to find tmt-cc and src/runtime */
static void find_self_dirs(char bin_dir[1024], char rt_dir[1024]) {
  bin_dir[0] = '\0';
  rt_dir[0] = '\0';
  const char *env_rt = getenv("TMT_RUNTIME_DIR");
  if (env_rt && env_rt[0]) snprintf(rt_dir, 1024, "%s", env_rt);

  char exe[PATH_MAX] = {0};
#ifdef __APPLE__
  extern int _NSGetExecutablePath(char *, uint32_t *);
  uint32_t sz = sizeof(exe);
  if (_NSGetExecutablePath(exe, &sz) == 0) {
    char real[PATH_MAX];
    if (realpath(exe, real)) snprintf(exe, sizeof(exe), "%s", real);
  }
#else
  ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n > 0) exe[n] = '\0';
#endif
  char *sl = strrchr(exe, '/');
  if (sl) {
    *sl = '\0';
    snprintf(bin_dir, 1024, "%s", exe);
    if (!rt_dir[0]) {
      /* Check ../src/runtime (dev build) and ../include/targeted-mutation-c (installed) */
      char cand[1280];
      struct stat st;
      snprintf(cand, sizeof(cand), "%s/../src/runtime/tmt_c_rt.h", bin_dir);
      if (stat(cand, &st) == 0) {
        snprintf(rt_dir, 1024, "%s/../src/runtime", bin_dir);
      } else {
        snprintf(rt_dir, 1024, "%s/../share/targeted-mutation-c/runtime", bin_dir);
      }
    }
  }
}

static void compute_stats(const tmt_mutant_list *mutants, tmt_stats *stats) {
  stats->total_mutants = (uint32_t)mutants->count;
  stats->killed = 0;
  stats->survived = 0;
  stats->reported_gaps = 0;
  stats->suppressed_gaps = 0;
  stats->unreached = 0;
  stats->non_viable = 0;
  stats->ignored = 0;
  stats->incomplete = 0;
  stats->unevaluated = 0;

  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    switch (m->verdict) {
      case TMT_V_KILLED:
        stats->killed++;
        break;
      case TMT_V_INPUT_GAP:
      case TMT_V_ASSERTION_GAP:
      case TMT_V_SOURCE_SURVIVOR:
      case TMT_V_PROBED_SURVIVOR:
      case TMT_V_UNTESTED_CHANGE:
      case TMT_V_WEAKENED_TEST:
        stats->survived++;
        if (m->suppressed) stats->suppressed_gaps++;
        else stats->reported_gaps++;
        break;
      case TMT_V_UNREACHED:
        stats->unreached++;
        break;
      case TMT_V_NON_VIABLE:
        stats->non_viable++;
        break;
      case TMT_V_IGNORED:
        stats->ignored++;
        break;
      case TMT_V_UNEVALUATED:
        stats->unevaluated++;
        stats->incomplete++;
        break;
      default:
        stats->incomplete++;
        break;
    }
  }
}

int tmt_run_list(const tmt_config *cfg, tmt_mutant_list *mutants, tmt_stats *stats) {
  memset(stats, 0, sizeof(*stats));
  char abs_proj[PATH_MAX];
  if (!realpath(cfg->project_dir, abs_proj)) {
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "project dir not found: %s", cfg->project_dir);
    return 1;
  }

  /* Scan all matched .c files directly with libclang */
  tmt_scan_opts sopts = {
    .project_root = abs_proj,
    .profile = cfg->profile,
    .include_headers = cfg->include_headers,
    .line_ranges = cfg->line_ranges,
    .line_range_count = cfg->line_range_count
  };

  for (int i = 0; i < cfg->include_count; i++) {
    char fpath[1280];
    if (cfg->include_globs[i][0] == '/') snprintf(fpath, sizeof(fpath), "%s", cfg->include_globs[i]);
    else snprintf(fpath, sizeof(fpath), "%s/%s", abs_proj, cfg->include_globs[i]);
    struct stat st;
    if (stat(fpath, &st) == 0 && S_ISREG(st.st_mode)) {
      tmt_site_list sites;
      if (tmt_ast_scan_file(fpath, cfg->include_globs[i], NULL, 0, &sopts, &sites) == 0) {
        stats->total_sites += (uint32_t)sites.count;
        for (size_t k = 0; k < sites.count; k++) {
          sites.items[k].site_id = (uint32_t)k;
          tmt_expand_site_mutants(&sites.items[k], 0, cfg->profile, mutants);
        }
      }
      tmt_site_list_free(&sites);
    }
  }
  stats->total_mutants = (uint32_t)mutants->count;
  return 0;
}

typedef struct worker_pool_s {
  const tmt_config *cfg;
  const char *abs_proj;
  const char *workdir;
  const char *ckpt_fp;
  uint64_t manifest_bid;
  double mutant_timeout;
  const trace_summary *base_ts;
  tmt_mutant_list *mutants;
  tmt_stats *stats;
  pthread_mutex_t mu;
  size_t next_idx;
} worker_pool;

static void *eval_worker_fn(void *arg) {
  worker_pool *wp = (worker_pool *)arg;
  for (;;) {
    uint32_t sig_code = 0;
    if (tmt_runner_interrupted(&sig_code)) {
      pthread_mutex_lock(&wp->mu);
      wp->stats->interrupted = true;
      wp->stats->interrupted_code = sig_code;
      pthread_mutex_unlock(&wp->mu);
      break;
    }

    pthread_mutex_lock(&wp->mu);
    if (wp->next_idx >= wp->mutants->count) {
      pthread_mutex_unlock(&wp->mu);
      break;
    }
    size_t i = wp->next_idx++;
    pthread_mutex_unlock(&wp->mu);

    tmt_mutant *m = &wp->mutants->items[i];
    if (m->verdict != 0) continue;

    /* Isolated source replay path (--source-only, pr-revert, or non-probe-eligible candidates) */
    if (!m->probe_eligible || wp->cfg->profile == TMT_PROFILE_SOURCE_ONLY || m->rule == TMT_RULE_PR_REVERT) {
      double t0 = tmt_now_sec();
      uint32_t sv = TMT_V_ERROR;
      char sev[32] = {0}, sdet[256] = {0};
      tmt_source_replay_mutant(wp->cfg, wp->abs_proj, wp->workdir, i, wp->mutant_timeout, m, &sv, sev, sdet);
      if (tmt_runner_interrupted(&sig_code)) {
        pthread_mutex_lock(&wp->mu);
        wp->stats->interrupted = true;
        wp->stats->interrupted_code = sig_code;
        m->verdict = TMT_V_UNEVALUATED;
        pthread_mutex_unlock(&wp->mu);
        break;
      }
      m->verdict = sv;
      m->duration_sec = tmt_now_sec() - t0;
      snprintf(m->evidence, sizeof(m->evidence), "%s", sev);
      if (sdet[0]) snprintf(m->detail, sizeof(m->detail), "%s", sdet);
      pthread_mutex_lock(&wp->mu);
      wp->stats->source_replays++;
      tmt_checkpoint_append(wp->cfg->checkpoint_path, wp->ckpt_fp, m);
      pthread_mutex_unlock(&wp->mu);
      continue;
    }

    const tmt_rt_slot *bslot = (m->site_id < TMT_RT_MAX_SITES) ? &wp->base_ts->slots[m->site_id] : NULL;
    if (!bslot || (!bslot->reached && bslot->count == 0)) {
      if (!wp->cfg->verify_unreached) {
        m->verdict = TMT_V_UNREACHED;
        snprintf(m->evidence, sizeof(m->evidence), "observed");
        pthread_mutex_lock(&wp->mu);
        tmt_checkpoint_append(wp->cfg->checkpoint_path, wp->ckpt_fp, m);
        pthread_mutex_unlock(&wp->mu);
        continue;
      }
    }

    /* F* verified interval / order-mask analysis */
    bool provable_input_gap = false;
    if (bslot && bslot->reached && m->dom >= TMT_DOM_I32 && m->dom <= TMT_DOM_U64) {
      if (m->rule == TMT_RULE_CMP_BOUNDARY || m->rule == TMT_RULE_CMP_NEGATION) {
        if (TmtCInterval_eval_order_mask_agrees(m->orig_op, m->mut_op_or_mode, bslot->order_mask)) {
          provable_input_gap = true;
          if (m->rule == TMT_RULE_CMP_BOUNDARY && bslot->rhs_const) {
            char vbuf[64];
            format_val_from_rank(m->dom, bslot->last_rhs, vbuf, sizeof(vbuf));
            snprintf(m->witness, sizeof(m->witness), "add input where lhs == %s", vbuf);
          }
        }
      } else if (m->rule == TMT_RULE_INT_THRESHOLD && bslot->rhs_const) {
        TmtCInterval_obs_u64 obs = {
          bslot->has_below != 0, bslot->max_below, bslot->has_eq != 0,
          bslot->has_above != 0, bslot->min_above
        };
        TmtCInterval_threshold_plan_u64 plan;
        if (m->dom == TMT_DOM_I32) plan = TmtCInterval_synthesize_i32(m->orig_op, bslot->last_rhs, obs);
        else if (m->dom == TMT_DOM_U32) plan = TmtCInterval_synthesize_u32(m->orig_op, bslot->last_rhs, obs);
        else if (m->dom == TMT_DOM_I64) plan = TmtCInterval_synthesize_i64(m->orig_op, bslot->last_rhs, obs);
        else plan = TmtCInterval_synthesize_u64(m->orig_op, bslot->last_rhs, obs);

        uint64_t param_rank = (m->dom == TMT_DOM_I32 || m->dom == TMT_DOM_I64)
                              ? tmt_rt_rank_i64((int64_t)m->param_u64) : m->param_u64;
        if (plan.has_lower && param_rank == plan.lower_threshold) {
          provable_input_gap = true;
          char wbuf[64], lo_s[64], hi_s[64];
          format_val_from_rank(m->dom, plan.lower_witness, wbuf, sizeof(wbuf));
          format_val_from_rank(m->dom, plan.undist_lo, lo_s, sizeof(lo_s));
          format_val_from_rank(m->dom, plan.undist_hi, hi_s, sizeof(hi_s));
          snprintf(m->witness, sizeof(m->witness), "add input where lhs == %s", wbuf);
          snprintf(m->interval_str, sizeof(m->interval_str), "[%s, %s]", lo_s, hi_s);
        } else if (plan.has_upper && param_rank == plan.upper_threshold) {
          provable_input_gap = true;
          char wbuf[64], lo_s[64], hi_s[64];
          format_val_from_rank(m->dom, plan.upper_witness, wbuf, sizeof(wbuf));
          format_val_from_rank(m->dom, plan.undist_lo, lo_s, sizeof(lo_s));
          format_val_from_rank(m->dom, plan.undist_hi, hi_s, sizeof(hi_s));
          snprintf(m->witness, sizeof(m->witness), "add input where lhs == %s", wbuf);
          snprintf(m->interval_str, sizeof(m->interval_str), "[%s, %s]", lo_s, hi_s);
        }
      }
    }

    if (provable_input_gap && wp->cfg->deterministic && !wp->cfg->verify_survivors) {
      m->verdict = TMT_V_INPUT_GAP;
      snprintf(m->evidence, sizeof(m->evidence), "observed");
      pthread_mutex_lock(&wp->mu);
      wp->stats->avoided_replays++;
      tmt_checkpoint_append(wp->cfg->checkpoint_path, wp->ckpt_fp, m);
      pthread_mutex_unlock(&wp->mu);
      continue;
    }

    /* Probe replay */
    char trial_dir[1280];
    snprintf(trial_dir, sizeof(trial_dir), "%s/trial-%zu", wp->workdir, i);
    tmt_mkdir_p(trial_dir);

    char env_td[1400], env_mut[256];
    snprintf(env_td, sizeof(env_td), "TMT_C_TRACE_DIR=%s", trial_dir);
    snprintf(env_mut, sizeof(env_mut), "TMT_C_MUTANT=%u:%016" PRIx64 ":%u:%u:%u:%u:%016" PRIx64,
             TMT_RT_ABI_VERSION, wp->manifest_bid, m->site_id, m->rule,
             m->mut_op_or_mode, m->is_unsigned ? 0u : 1u, m->param_u64);
    const char *trial_env[] = { env_td, env_mut, NULL };

    tmt_proc_result r;
    tmt_runner_exec(wp->cfg->test_cmd, wp->abs_proj, trial_env, wp->mutant_timeout, wp->cfg->kill_grace_sec, wp->cfg->network_none, &r);
    m->duration_sec = r.elapsed_sec;

    if (tmt_runner_interrupted(&sig_code)) {
      rm_rf_dir(trial_dir);
      pthread_mutex_lock(&wp->mu);
      wp->stats->interrupted = true;
      wp->stats->interrupted_code = sig_code;
      m->verdict = TMT_V_UNEVALUATED;
      pthread_mutex_unlock(&wp->mu);
      break;
    }

    trace_summary ts;
    trace_summary_init(&ts);
    collect_trace_dir(trial_dir, wp->manifest_bid, r.stderr_tail, &ts);

    bool is_cmp_rule = (m->rule >= TMT_RULE_CMP_BOUNDARY && m->rule <= TMT_RULE_CMP_MARGIN);
    bool slot_diverged = (m->site_id < TMT_RT_MAX_SITES && ts.slots[m->site_id].diverged != 0) || ts.any_diverged_event;
    bool slot_reached = (m->site_id < TMT_RT_MAX_SITES && ts.slots[m->site_id].reached != 0) || ts.any_reached_event;
    bool slot_overflow = (m->site_id < TMT_RT_MAX_SITES && ts.slots[m->site_id].overflow_hit != 0);

    bool inc_to = false, inc_grace = false, inc_force = false;
    if (ts.any_error_marker || ts.any_corrupt_done || ts.any_overflow_or_reentrant || ts.expected_build_starts == 0) {
      m->verdict = TMT_V_ERROR;
      snprintf(m->evidence, sizeof(m->evidence), "replayed");
      snprintf(m->detail, sizeof(m->detail), "trace integrity failure during trial");
    } else if (slot_overflow && m->rule == TMT_RULE_CMP_MARGIN) {
      m->verdict = TMT_V_NON_VIABLE;
      snprintf(m->evidence, sizeof(m->evidence), "replayed");
      snprintf(m->detail, sizeof(m->detail), "variable RHS reached domain endpoint");
    } else if (r.timed_out) {
      inc_to = true;
      inc_grace = r.grace_exited;
      inc_force = r.forced_kill;
      if (wp->cfg->timeout_as_killed && (slot_diverged || (!is_cmp_rule && slot_reached))) {
        bool ok_kill = slot_diverged;
        if (!ok_kill) {
          tmt_proc_result ctrl_r;
          const char *ctrl_env[] = { NULL };
          tmt_runner_exec(wp->cfg->test_cmd, wp->abs_proj, ctrl_env, wp->mutant_timeout, wp->cfg->kill_grace_sec, wp->cfg->network_none, &ctrl_r);
          ok_kill = (ctrl_r.exit_code == 0 && !ctrl_r.timed_out);
        }
        if (ok_kill) {
          m->verdict = TMT_V_KILLED;
          snprintf(m->evidence, sizeof(m->evidence), "timeout-killed");
          snprintf(m->timeout_evidence, sizeof(m->timeout_evidence), "%s", slot_diverged ? "diverged" : "reached");
        } else {
          m->verdict = TMT_V_TIMEOUT;
          snprintf(m->evidence, sizeof(m->evidence), "replayed");
        }
      } else {
        m->verdict = TMT_V_TIMEOUT;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      }
    } else if (r.term_sig != 0 || r.exit_code != 0) {
      if (slot_diverged) {
        m->verdict = TMT_V_KILLED;
        snprintf(m->evidence, sizeof(m->evidence), r.term_sig != 0 ? "replayed-crash" : "replayed");
        snprintf(m->killed_by, sizeof(m->killed_by), "%s", wp->cfg->test_cmd);
      } else if (!is_cmp_rule && slot_reached) {
        /* Independent trace dir for serial recheck + control run */
        char recheck_dir[1280];
        snprintf(recheck_dir, sizeof(recheck_dir), "%s/recheck-%zu", wp->workdir, i);
        tmt_mkdir_p(recheck_dir);
        char env_rtd[1400];
        snprintf(env_rtd, sizeof(env_rtd), "TMT_C_TRACE_DIR=%s", recheck_dir);
        const char *recheck_env[] = { env_rtd, env_mut, NULL };
        tmt_proc_result ctrl_r, mut_r2;
        const char *ctrl_env[] = { NULL };
        tmt_runner_exec(wp->cfg->test_cmd, wp->abs_proj, ctrl_env, wp->mutant_timeout, wp->cfg->kill_grace_sec, wp->cfg->network_none, &ctrl_r);
        tmt_runner_exec(wp->cfg->test_cmd, wp->abs_proj, recheck_env, wp->mutant_timeout, wp->cfg->kill_grace_sec, wp->cfg->network_none, &mut_r2);
        trace_summary ts2;
        trace_summary_init(&ts2);
        collect_trace_dir(recheck_dir, wp->manifest_bid, mut_r2.stderr_tail, &ts2);
        bool r2_reached = (m->site_id < TMT_RT_MAX_SITES && ts2.slots[m->site_id].reached != 0) || ts2.any_reached_event;
        trace_summary_free(&ts2);
        rm_rf_dir(recheck_dir);

        if (ctrl_r.exit_code == 0 && !ctrl_r.timed_out && (mut_r2.term_sig != 0 || mut_r2.exit_code != 0) && r2_reached) {
          m->verdict = TMT_V_KILLED;
          snprintf(m->evidence, sizeof(m->evidence), mut_r2.term_sig != 0 ? "replayed-crash" : "replayed");
          snprintf(m->killed_by, sizeof(m->killed_by), "%s (confirmed)", wp->cfg->test_cmd);
        } else {
          m->verdict = (ctrl_r.exit_code != 0) ? TMT_V_ERROR : TMT_V_UNSTABLE;
          snprintf(m->evidence, sizeof(m->evidence), "replayed");
          snprintf(m->detail, sizeof(m->detail), "failure did not reproduce cleanly against control");
        }
      } else {
        m->verdict = TMT_V_UNSTABLE;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        snprintf(m->detail, sizeof(m->detail), "abnormal exit without proven divergence");
      }
    } else {
      if (ts.any_missing_done) {
        m->verdict = TMT_V_ERROR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        snprintf(m->detail, sizeof(m->detail), "missing .done trace on passing trial");
      } else if (provable_input_gap && !slot_diverged) {
        m->verdict = TMT_V_INPUT_GAP;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      } else if (slot_diverged) {
        m->verdict = TMT_V_ASSERTION_GAP;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      } else if (!slot_reached) {
        m->verdict = TMT_V_UNREACHED;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      } else {
        m->verdict = TMT_V_PROBED_SURVIVOR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      }
    }

    trace_summary_free(&ts);
    rm_rf_dir(trial_dir);

    pthread_mutex_lock(&wp->mu);
    wp->stats->probe_replays++;
    if (inc_to) wp->stats->timed_out++;
    if (inc_grace) wp->stats->grace_exited++;
    if (inc_force) wp->stats->forced_kills++;
    tmt_checkpoint_append(wp->cfg->checkpoint_path, wp->ckpt_fp, m);
    pthread_mutex_unlock(&wp->mu);
  }
  return NULL;
}

int tmt_run_analyze(const tmt_config *cfg_in, tmt_mutant_list *mutants, tmt_stats *stats) {
  tmt_config eff_cfg = *cfg_in;
  const tmt_config *cfg = &eff_cfg;
  memset(stats, 0, sizeof(*stats));
  double t_start = tmt_now_sec();
  tmt_runner_install_signal_handlers();

  if (!cfg->build_cmd[0] || !cfg->test_cmd[0]) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "analyze requires --build-cmd and --test-cmd (or tmt.toml)");
    return 1;
  }

  char abs_proj[PATH_MAX];
  if (!realpath(cfg->project_dir, abs_proj)) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "invalid project dir '%s'", cfg->project_dir);
    return 1;
  }

  /* Apply --since <REV> diff scope and --undo-changes revert candidates */
  tmt_mutant_list undo_mutants = {0};
  if (eff_cfg.since_rev[0]) {
    char gerr[256] = {0};
    if (tmt_git_apply_since(&eff_cfg, abs_proj, &undo_mutants, gerr, sizeof(gerr)) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s", gerr);
      tmt_mutant_list_free(&undo_mutants);
      return 1;
    }
  }

  char bin_dir[1024], rt_dir[1024];
  find_self_dirs(bin_dir, rt_dir);

  char workdir[1024];
  bool temp_workdir = false;
  if (cfg->work_dir[0]) {
    snprintf(workdir, sizeof(workdir), "%s", cfg->work_dir);
    tmt_mkdir_p(workdir);
  } else {
    const char *tmp_base = getenv("TMPDIR");
    if (!tmp_base || !tmp_base[0]) tmp_base = "/tmp";
    int wn = snprintf(workdir, sizeof(workdir), "%s/tmt-c-XXXXXX", tmp_base);
    if (wn <= 0 || (size_t)wn >= sizeof(workdir) || !mkdtemp(workdir)) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "failed to create temporary work dir");
      return 1;
    }
    temp_workdir = true;
  }

  /* 1. Instrumented build via CC=tmt-cc / CXX=tmt-cxx */
  uint64_t build_id = tmt_fnv1a64(abs_proj, strlen(abs_proj)) ^ (uint64_t)getpid() ^ ((uint64_t)time(NULL) << 16);
  if (build_id == 0) build_id = 1ULL;

  char env_cc[1200], env_cxx[1200], env_wd[1200], env_pr[1200], env_rt[1200], env_bid[64], env_prof[32];
  char env_inc[2048] = "TMT_INCLUDE_GLOBS=";
  char env_exc[2048] = "TMT_EXCLUDE_GLOBS=";
  char env_lines[2048] = "TMT_LINE_RANGES=";
  snprintf(env_cc, sizeof(env_cc), "CC=%s/tmt-cc", bin_dir);
  snprintf(env_cxx, sizeof(env_cxx), "CXX=%s/tmt-cxx", bin_dir);
  snprintf(env_wd, sizeof(env_wd), "TMT_WORK_DIR=%s", workdir);
  snprintf(env_pr, sizeof(env_pr), "TMT_PROJECT_ROOT=%s", abs_proj);
  snprintf(env_rt, sizeof(env_rt), "TMT_RUNTIME_DIR=%s", rt_dir);
  snprintf(env_bid, sizeof(env_bid), "TMT_BUILD_ID=%016" PRIx64, build_id);
  snprintf(env_prof, sizeof(env_prof), "TMT_PROFILE=%d", cfg->profile);

  for (int i = 0; i < cfg->include_count; i++) {
    if (i > 0) strncat(env_inc, ":", sizeof(env_inc) - strlen(env_inc) - 1);
    strncat(env_inc, cfg->include_globs[i], sizeof(env_inc) - strlen(env_inc) - 1);
  }
  for (int i = 0; i < cfg->exclude_count; i++) {
    if (i > 0) strncat(env_exc, ":", sizeof(env_exc) - strlen(env_exc) - 1);
    strncat(env_exc, cfg->exclude_globs[i], sizeof(env_exc) - strlen(env_exc) - 1);
  }
  for (int i = 0; i < cfg->line_range_count; i++) {
    char seg[600];
    snprintf(seg, sizeof(seg), "%s%s:%u-%u", i > 0 ? ";" : "",
             cfg->line_ranges[i].path, cfg->line_ranges[i].first, cfg->line_ranges[i].last);
    strncat(env_lines, seg, sizeof(env_lines) - strlen(env_lines) - 1);
  }

  const char *build_env[] = {
    env_cc, env_cxx, env_wd, env_pr, env_rt, env_bid, env_prof, env_inc, env_exc, env_lines, NULL
  };

  if (cfg->progress && !cfg->quiet) {
    fprintf(stderr, "[tmtc] building instrumented target...\n");
  }
  tmt_proc_result bres;
  tmt_runner_exec(cfg->build_cmd, abs_proj, build_env, cfg->build_timeout_sec, cfg->kill_grace_sec, false, &bres);
  if (bres.exit_code != 0 || bres.timed_out) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "instrumented build failed (exit=%d): %s", bres.exit_code, bres.stderr_tail);
    if (temp_workdir) rm_rf_dir(workdir);
    return 1;
  }

  /* 2. Load finalized link-time manifests */
  tmt_site_list sites = {0};
  uint64_t manifest_bid = build_id;
  bool obj_mismatch = false;
  load_manifests(workdir, &manifest_bid, &sites, &obj_mismatch);
  stats->total_sites = (uint32_t)sites.count;

  /* Expand sites into mutants respecting rule/candidate/shard filters */
  tmt_mutant_list all_mutants = {0};
  for (size_t i = 0; i < sites.count; i++) {
    tmt_expand_site_mutants(&sites.items[i], manifest_bid, cfg->profile, &all_mutants);
  }
  for (size_t i = 0; i < undo_mutants.count; i++) {
    tmt_mutant_list_push(&all_mutants, &undo_mutants.items[i]);
  }
  tmt_mutant_list_free(&undo_mutants);
  for (size_t i = 0; i < all_mutants.count; i++) {
    tmt_mutant *m = &all_mutants.items[i];
    if (rule_filtered(cfg, m->rule)) continue;
    if (cfg->candidate_filter[0] && strncmp(m->id, cfg->candidate_filter, strlen(cfg->candidate_filter)) != 0) continue;
    if (cfg->shard_count > 0 && ((int)(i % (size_t)cfg->shard_count) + 1) != cfg->shard_index) continue;
    tmt_mutant_list_push(mutants, m);
  }
  tmt_mutant_list_free(&all_mutants);

  /* Detect instrumentation failures logged by tmt-cc */
  char ifail_path[1280];
  snprintf(ifail_path, sizeof(ifail_path), "%s/inst-failures.log", workdir);
  struct stat ifst;
  bool has_inst_failures = (stat(ifail_path, &ifst) == 0 && ifst.st_size > 0);

  if (obj_mismatch || has_inst_failures) {
    if (mutants->count == 0) {
      stats->incomplete = 1;
    } else {
      for (size_t i = 0; i < mutants->count; i++) {
        mutants->items[i].verdict = TMT_V_ERROR;
        snprintf(mutants->items[i].detail, sizeof(mutants->items[i].detail),
                 "%s", obj_mismatch ? "linked object SHA-256 mismatch with sidecar" : "instrumentation failed for target source");
      }
      compute_stats(mutants, stats);
    }
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 3;
  }

  /* 3. Baseline run with full trace completion verification */
  char base_tdir[1280];
  snprintf(base_tdir, sizeof(base_tdir), "%s/trace-baseline", workdir);
  tmt_mkdir_p(base_tdir);
  char env_tdir[1400];
  snprintf(env_tdir, sizeof(env_tdir), "TMT_C_TRACE_DIR=%s", base_tdir);
  const char *base_env[] = { env_tdir, NULL };

  if (cfg->progress && !cfg->quiet) {
    fprintf(stderr, "[tmtc] running baseline test suite (%zu sites, %zu mutants)...\n",
            sites.count, mutants->count);
  }
  tmt_proc_result tres;
  tmt_runner_exec(cfg->test_cmd, abs_proj, base_env, cfg->baseline_timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres);
  stats->baseline_sec = tres.elapsed_sec;

  if (tres.exit_code != 0 || tres.timed_out) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "baseline test suite failed (exit=%d, timed_out=%d): %s",
             tres.exit_code, tres.timed_out ? 1 : 0, tres.stderr_tail);
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 1;
  }

  trace_summary base_ts;
  trace_summary_init(&base_ts);
  collect_trace_dir(base_tdir, manifest_bid, tres.stderr_tail, &base_ts);

  bool has_probe_sites = false;
  for (size_t i = 0; i < mutants->count; i++) {
    if (mutants->items[i].probe_eligible) { has_probe_sites = true; break; }
  }
  bool baseline_trace_incomplete =
    (cfg->profile != TMT_PROFILE_SOURCE_ONLY && has_probe_sites && base_ts.expected_build_starts == 0) ||
    base_ts.any_missing_done || base_ts.any_corrupt_done ||
    base_ts.any_error_marker || base_ts.any_overflow_or_reentrant;

  if (baseline_trace_incomplete) {
    for (size_t i = 0; i < mutants->count; i++) {
      if (mutants->items[i].verdict == TMT_V_IGNORED) continue;
      mutants->items[i].verdict = TMT_V_ERROR;
      snprintf(mutants->items[i].evidence, sizeof(mutants->items[i].evidence), "static");
      snprintf(mutants->items[i].detail, sizeof(mutants->items[i].detail),
               "baseline trace incomplete (starts=%d expected_build=%d missing_done=%d corrupt=%d err=%d ovf=%d)",
               base_ts.start_count, base_ts.expected_build_starts,
               base_ts.any_missing_done ? 1 : 0, base_ts.any_corrupt_done ? 1 : 0,
               base_ts.any_error_marker ? 1 : 0, base_ts.any_overflow_or_reentrant ? 1 : 0);
    }
    compute_stats(mutants, stats);
    stats->total_sec = tmt_now_sec() - t_start;
    trace_summary_free(&base_ts);
    tmt_site_list_free(&sites);
    if (temp_workdir) rm_rf_dir(workdir);
    return 3;
  }

  /* 4. Apply checkpoint with full fingerprint (test_cmd + build_cmd + profile + timeout policy + sites) */
  tmt_strbuf fp_in;
  sb_init(&fp_in);
  sb_appendf(&fp_in, "%s|%s|%d|%d", cfg->build_cmd, cfg->test_cmd, cfg->profile, cfg->timeout_as_killed ? 1 : 0);
  for (size_t i = 0; i < mutants->count; i++) {
    sb_appendf(&fp_in, "|%s:%u", mutants->items[i].id, mutants->items[i].line);
  }
  char ckpt_fp[65];
  tmt_sha256_hex((const uint8_t *)fp_in.data, fp_in.len, ckpt_fp);
  sb_free(&fp_in);
  if (cfg->checkpoint_path[0]) {
    if (tmt_checkpoint_load(cfg->checkpoint_path, ckpt_fp, mutants, cfg->checkpoint_reset_on_mismatch) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error),
               "checkpoint '%s' fingerprint mismatch (use --checkpoint-reset-on-mismatch to reset)", cfg->checkpoint_path);
      trace_summary_free(&base_ts);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
  }

  double mutant_timeout = cfg->timeout_sec > 0.0 ? cfg->timeout_sec : (5.0 + 5.0 * stats->baseline_sec);
  if (mutant_timeout < 5.0) mutant_timeout = 5.0;

  /* 5. Evaluate mutants via parallel worker pool (-j N) */
  if (!cfg->report_only && mutants->count > 0) {
    worker_pool wp;
    memset(&wp, 0, sizeof(wp));
    wp.cfg = cfg;
    wp.abs_proj = abs_proj;
    wp.workdir = workdir;
    wp.ckpt_fp = ckpt_fp;
    wp.manifest_bid = manifest_bid;
    wp.mutant_timeout = mutant_timeout;
    wp.base_ts = &base_ts;
    wp.mutants = mutants;
    wp.stats = stats;
    pthread_mutex_init(&wp.mu, NULL);

    int njobs = cfg->jobs;
    if (njobs < 1) njobs = 1;
    if (njobs > 32) njobs = 32;
    if ((size_t)njobs > mutants->count) njobs = (int)mutants->count;

    if (njobs == 1) {
      eval_worker_fn(&wp);
    } else {
      pthread_t threads[32];
      int created = 0;
      for (int t = 0; t < njobs; t++) {
        if (pthread_create(&threads[created], NULL, eval_worker_fn, &wp) == 0) created++;
      }
      if (created < njobs) eval_worker_fn(&wp);
      for (int t = 0; t < created; t++) pthread_join(threads[t], NULL);
    }
    pthread_mutex_destroy(&wp.mu);

    if (stats->interrupted) {
      for (size_t j = 0; j < mutants->count; j++) {
        if (mutants->items[j].verdict == 0) mutants->items[j].verdict = TMT_V_UNEVALUATED;
      }
    }
  }

  /* 5b. --audit N: cross-check up to N probe-evaluated mutants against isolated source rebuild */
  if (cfg->audit_count > 0 && !stats->interrupted && !cfg->report_only) {
    int audited = 0;
    for (size_t i = 0; i < mutants->count && audited < cfg->audit_count; i++) {
      uint32_t sig_code = 0;
      if (tmt_runner_interrupted(&sig_code)) {
        stats->interrupted = true;
        stats->interrupted_code = sig_code;
        break;
      }
      tmt_mutant *m = &mutants->items[i];
      if (!m->probe_eligible || m->rule == TMT_RULE_PR_REVERT) continue;
      bool probe_killed = (m->verdict == TMT_V_KILLED);
      bool probe_survived = (m->verdict == TMT_V_INPUT_GAP || m->verdict == TMT_V_ASSERTION_GAP ||
                             m->verdict == TMT_V_PROBED_SURVIVOR);
      if (!probe_killed && !probe_survived) continue;

      uint32_t sv = TMT_V_ERROR;
      char sev[32] = {0}, sdet[256] = {0};
      tmt_source_replay_mutant(cfg, abs_proj, workdir, 100000 + i, mutant_timeout, m, &sv, sev, sdet);
      if (tmt_runner_interrupted(&sig_code)) {
        stats->interrupted = true;
        stats->interrupted_code = sig_code;
        break;
      }
      stats->source_replays++;
      audited++;

      bool src_killed = (sv == TMT_V_KILLED);
      bool src_survived = (sv == TMT_V_SOURCE_SURVIVOR);
      if (sv == TMT_V_ERROR || sv == TMT_V_TIMEOUT || sv == TMT_V_NON_VIABLE ||
          (probe_killed && src_survived) || (probe_survived && src_killed)) {
        m->verdict = TMT_V_AUDIT_DISAGREEMENT;
        snprintf(m->evidence, sizeof(m->evidence), "source-replay");
        snprintf(m->detail, sizeof(m->detail), "audit disagreement: probe=%s vs source-rebuild=%s",
                 probe_killed ? "killed" : "survived", tmt_verdict_name(sv));
      }
    }
  }

  /* 6. Apply baseline suppression if configured */
  bool io_error = false;
  if (cfg->baseline_path[0]) {
    char berr[256];
    if (tmt_baseline_apply(cfg->baseline_path, mutants, berr, sizeof(berr)) != 0) {
      fprintf(stderr, "targeted-mutation-c: %s\n", berr);
      io_error = true;
    }
  }

  compute_stats(mutants, stats);
  stats->total_sec = tmt_now_sec() - t_start;

  if (cfg->write_baseline_path[0]) {
    char berr[256];
    if (tmt_baseline_write(cfg->write_baseline_path, mutants, cfg->replace_baseline, stats, berr, sizeof(berr)) != 0) {
      fprintf(stderr, "targeted-mutation-c: %s\n", berr);
      io_error = true;
    }
  }

  trace_summary_free(&base_ts);
  tmt_site_list_free(&sites);
  if (temp_workdir) rm_rf_dir(workdir);

  bool empty_or_gate = (cfg->fail_on_empty && stats->total_mutants == 0) ||
                       (cfg->require_reached && (stats->killed + stats->survived == 0));
  double denom = (double)(stats->killed + stats->survived);
  bool below_min = (cfg->min_score >= 0.0 && denom > 0.0 && (100.0 * (double)stats->killed / denom) < cfg->min_score);

  return (int)TmtCTypes_compute_exit_code(
    stats->interrupted ? stats->interrupted_code : 0u,
    stats->baseline_failed || io_error,
    stats->incomplete,
    stats->reported_gaps,
    below_min,
    empty_or_gate);
}
