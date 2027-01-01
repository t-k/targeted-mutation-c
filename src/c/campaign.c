#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#endif

#include "tmt_internal.h"
#include "tmt_gate_policy.h"
#include "tmt_merge_policy.h"
#include "tmt_trace_policy.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#ifndef __APPLE__
#include <sys/syscall.h>
#endif
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct trace_summary_s {
  tmt_rt_slot *slots; /* TMT_RT_MAX_SITES (NULL in single-target replay mode) */
  uint32_t target_site_id;
  tmt_rt_slot target_slot;
  bool single_target;
  int start_count;
  int expected_build_starts;
  int done_count;
  bool any_missing_done;
  bool any_missing_fork_done;
  int missing_fork_done_count;   /* fork children and processes started by a traced process */
  int missing_exec_done_count;   /* of them, processes a traced process started (exec) */
  long missing_done_pid;         /* the first process the test command started that left no .done */
  char missing_done_prog[40];    /* its program name ("" when unknown) */
  bool any_alive_fork_child;
  int alive_fork_child_count;
  bool any_late_obs;
  bool any_corrupt_done;
  bool any_error_marker;
  bool any_overflow_or_reentrant;
  bool any_reached_event;
  bool any_diverged_event;
  bool any_overflow_event;
} trace_summary;

static int trace_summary_init_full(trace_summary *ts) {
  memset(ts, 0, sizeof(*ts));
  ts->slots = (tmt_rt_slot *)calloc(TMT_RT_MAX_SITES, sizeof(tmt_rt_slot));
  if (!ts->slots) return -1;
  return 0;
}

static void trace_summary_init_target(trace_summary *ts, uint32_t target_site_id) {
  memset(ts, 0, sizeof(*ts));
  ts->single_target = true;
  ts->target_site_id = target_site_id;
}

static void trace_summary_free(trace_summary *ts) {
  free(ts->slots);
  memset(ts, 0, sizeof(*ts));
}

/* Remove a directory this run made. Never crosses a mount: what a test left mounted there is not ours */
static void rm_rf_dir(const char *dir) {
  if (!tmt_runner_rm_rf_safe(dir)) {
    char clean[PATH_MAX];
    tmt_sanitize_terminal(dir, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: note: could not remove all of %s (something mounted or protected in it?)\n", clean);
  }
}

typedef struct staged_slot_s {
  uint32_t sid;
  tmt_rt_slot slot;
} staged_slot;

/* Parse a single .done file, verify HDR, build_id, FNV-1a checksum, no trailing bytes,
   and merge via PAL kernel ONLY after full checksum verification passes. */
static bool parse_and_merge_done(const char *path, uint64_t expected_build_id, trace_summary *ts) {
  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) return false;

  uint64_t hash = 14695981039346656037ULL;
  uint64_t count_seen = 0;
  bool got_hdr = false;
  bool got_end = false;
  bool ok = true;
  bool file_overflow_or_reentrant = false;

  staged_slot *staged = NULL;
  size_t staged_count = 0, staged_cap = 0;
  tmt_rt_slot staged_target;
  memset(&staged_target, 0, sizeof(staged_target));
  bool has_staged_target = false;

  /* Reject embedded NUL bytes anywhere in the trace file */
  if (memchr(buf, '\0', len) != NULL) {
    free(buf);
    return false;
  }

  char *end_ptr = buf + len;
  char *line = buf;
  while (line && line < end_ptr) {
    char *nl = (char *)memchr(line, '\n', (size_t)(end_ptr - line));
    size_t lbytes = nl ? (size_t)(nl - line + 1) : (size_t)(end_ptr - line);
    if (got_end) {
      /* Trailing data after END is corruption */
      ok = false;
      break;
    }
    if (lbytes >= 4 && strncmp(line, "END\t", 4) == 0) {
      if (nl) *nl = '\0'; /* NUL-terminate so sscanf is O(line_len), not O(remaining_buf) */
      unsigned long long cnt = 0, hhex = 0, ovf = 0, reent = 0;
      unsigned sf = 0;
      int consumed = 0;
      if (sscanf(line + 4, "%llu\t%llx\t%llu\t%llu\t%u%n", &cnt, &hhex, &ovf, &reent, &sf, &consumed) == 5 &&
          line[4 + consumed] == '\0') {
        got_end = true;
        if (cnt != count_seen || hhex != hash) ok = false;
        if (ovf > 0 || reent > 0 || sf > 0) file_overflow_or_reentrant = true;
      } else {
        ok = false;
      }
      line = nl ? nl + 1 : end_ptr;
      continue;
    }

    /* Update checksum over raw line including '\n' BEFORE NUL-terminating */
    for (size_t i = 0; i < lbytes; i++) {
      hash ^= (uint64_t)(unsigned char)line[i];
      hash *= 1099511628211ULL;
    }
    if (nl) *nl = '\0';

    if (strncmp(line, "HDR\t", 4) == 0) {
      unsigned abi = 0, inv = 0;
      unsigned long long bid = 0;
      int consumed = 0;
      if (sscanf(line + 4, "%u\t%llx\t%u%n", &abi, &bid, &inv, &consumed) != 3 ||
          line[4 + consumed] != '\0' ||
          abi != TMT_RT_ABI_VERSION || inv != 0 ||
          (expected_build_id != 0 && bid != expected_build_id)) {
        ok = false;
      } else {
        got_hdr = true;
      }
    } else if (strncmp(line, "S\t", 2) == 0) {
      unsigned sid = 0, dom = 0, op = 0, mask = 0, hb = 0, he = 0, ha = 0, rc = 0, ovh = 0, rch = 0, div = 0;
      unsigned long long cnt = 0, mb = 0, ma = 0, lr = 0;
      int consumed = 0;
      if (sscanf(line + 2, "%u\t%u\t%u\t%llu\t%u\t%u\t%llx\t%u\t%u\t%llx\t%u\t%llx\t%u\t%u\t%u%n",
                 &sid, &dom, &op, &cnt, &mask, &hb, &mb, &he, &ha, &ma, &rc, &lr, &ovh, &rch, &div, &consumed) == 15 &&
          line[2 + consumed] == '\0') {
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
          if (ts->single_target) {
            if (sid == ts->target_site_id) {
              tmt_rt_slot_merge(&staged_target, &s);
              has_staged_target = true;
            }
          } else if (ts->slots) {
            if (staged_count >= staged_cap) {
              size_t ncap = staged_cap ? staged_cap * 2 : 64;
              staged_slot *p = (staged_slot *)realloc(staged, ncap * sizeof(staged_slot));
              if (!p) { ok = false; break; }
              staged = p;
              staged_cap = ncap;
            }
            staged[staged_count].sid = sid;
            staged[staged_count].slot = s;
            staged_count++;
          }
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

  bool valid = got_hdr && got_end && ok;
  if (valid) {
    if (file_overflow_or_reentrant) ts->any_overflow_or_reentrant = true;
    if (ts->single_target) {
      if (has_staged_target) tmt_rt_slot_merge(&ts->target_slot, &staged_target);
    } else if (ts->slots) {
      for (size_t i = 0; i < staged_count; i++) {
        tmt_rt_slot_merge(&ts->slots[staged[i].sid], &staged[i].slot);
      }
    }
  }

  free(staged);
  free(buf);
  return valid;
}

static int check_event_file(const char *path, const char expected[2]) {
  struct stat st;
  if (stat(path, &st) != 0) {
    return (errno == ENOENT) ? 0 : -1; /* absent only on ENOENT; I/O or perm errors are integrity errors */
  }
  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) return -1; /* present but unreadable/corrupt */
  bool ok = (len == 2 && buf[0] == expected[0] && buf[1] == expected[1]);
  free(buf);
  return ok ? 1 : -1;
}

static void collect_trace_dir(const char *tdir, uint64_t expected_build_id,
                              const char *stderr_tail, bool saw_rt_err, trace_summary *ts) {
  if (saw_rt_err || (stderr_tail && strstr(stderr_tail, "[TMT_RT_ERR]") != NULL)) {
    ts->any_error_marker = true;
  }
  DIR *d = opendir(tdir);
  if (!d) return;
  /* The pids of the traced processes, and those of the processes (not fork children) that left
     no .done: one a traced process started is judged once all are known */
  typedef struct { long pid, ppid; char prog[40]; } missing_root;
  long *pids = NULL;
  size_t npids = 0, cap_pids = 0;
  missing_root *missing = NULL;
  size_t nmissing = 0, cap_missing = 0;

  struct dirent *de;
  /* Pass 1: inspect all rt-status-*.log files FIRST.
     Acquiring flock(LOCK_EX|LOCK_NB) establishes a happens-before boundary with all
     exited/exec'd children BEFORE fstat(sfd) and Pass 2 readdir(), preventing races
     where a child writes START_FAILED or .start right before exiting. */
  while ((de = readdir(d)) != NULL) {
    const char *name = de->d_name;
    size_t nl = strlen(name);
    if (strncmp(name, "rt-status-", 10) == 0 && nl > 14 && strcmp(name + nl - 4, ".log") == 0) {
      char spath[1280];
      int pn = snprintf(spath, sizeof(spath), "%s/%s", tdir, name);
      if (pn <= 0 || (size_t)pn >= sizeof(spath)) {
        ts->any_error_marker = true;
        continue;
      }
      int sfd = open(spath, O_RDONLY);
      if (sfd < 0) {
        ts->any_error_marker = true;
        continue;
      }
      if (flock(sfd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
          /* An un-exec'd instrumented child process is still alive holding the inherited lock */
          ts->any_alive_fork_child = true;
          ts->alive_fork_child_count++;
        } else {
          ts->any_error_marker = true;
        }
      }
      struct stat sst;
      if (fstat(sfd, &sst) != 0) {
        ts->any_error_marker = true;
      } else if (sst.st_size > 0) {
        /* A status log containing only LATE_OBS lines means a baseline probe ran during process
           teardown (atexit/destructor) after flush: disable baseline shortcuts without marking
           the entire run as an integrity error. Any other content remains an error marker. */
        size_t slen = (size_t)sst.st_size;
        char *sdata = slen < 65536 ? (char *)malloc(slen + 1) : NULL;
        bool only_late_obs = false;
        if (sdata) {
          ssize_t rd = pread(sfd, sdata, slen, 0);
          if (rd == (ssize_t)slen) {
            sdata[slen] = '\0';
            only_late_obs = true;
            char *p = sdata;
            while (*p) {
              char *nl = strchr(p, '\n');
              size_t ll = nl ? (size_t)(nl - p) : strlen(p);
              if (ll > 0 && !(ll == 8 && memcmp(p, "LATE_OBS", 8) == 0)) {
                only_late_obs = false;
                break;
              }
              p = nl ? nl + 1 : p + ll;
            }
          }
          free(sdata);
        }
        if (only_late_obs) {
          ts->any_late_obs = true;
        } else {
          ts->any_error_marker = true;
        }
      }
      close(sfd);
    } else if (strncmp(name, "rt-late-", 8) == 0 && nl > 12 && strcmp(name + nl - 4, ".log") == 0) {
      ts->any_late_obs = true;
    }
  }

  /* Pass 2: enumerate .fail, .start, .done, and event markers after the Pass 1 barrier */
  rewinddir(d);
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
      bool is_fork_child = false;
      long start_pid = 0, start_ppid = 0;
      char start_prog[40] = "";
      if (sbuf) {
        const char *at = strstr(sbuf, "PID ");
        if (at && (at == sbuf || at[-1] == '\n')) start_pid = strtol(at + 4, NULL, 10);
        at = strstr(sbuf, "\nPPID ");
        if (at) start_ppid = strtol(at + 6, NULL, 10);
        at = strstr(sbuf, "\nPROG ");
        if (at) {
          size_t k = 0;
          for (at += 6; *at && *at != '\n' && k + 1 < sizeof(start_prog); at++) start_prog[k++] = *at;
          start_prog[k] = '\0';
        }
        if (start_pid > 0) {
          if (npids == cap_pids) {
            size_t nc = cap_pids ? cap_pids * 2 : 16;
            long *np = (long *)realloc(pids, nc * sizeof(long));
            if (np) {
              pids = np;
              cap_pids = nc;
            }
          }
          if (npids < cap_pids) pids[npids++] = start_pid;
        }
        if (strstr(sbuf, "BUILD ") == NULL) {
          ts->any_corrupt_done = true;
        } else {
          char expect_str[64];
          snprintf(expect_str, sizeof(expect_str), "BUILD %016" PRIx64, expected_build_id);
          if (expected_build_id == 0 || strstr(sbuf, expect_str) != NULL) {
            matches_build = true;
            ts->expected_build_starts++;
          }
          if (strstr(sbuf, "\nFORKED 1\n") != NULL || strncmp(sbuf, "FORKED 1\n", 9) == 0) {
            is_fork_child = true;
          }
        }
        free(sbuf);
      } else {
        ts->any_corrupt_done = true;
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
        } else if (errno != ENOENT) {
          ts->any_corrupt_done = true;
        } else if (is_fork_child) {
          ts->any_missing_fork_done = true;
          ts->missing_fork_done_count++;
        } else {
          if (nmissing == cap_missing) {
            size_t nc = cap_missing ? cap_missing * 2 : 8;
            missing_root *nm = (missing_root *)realloc(missing, nc * sizeof(missing_root));
            if (nm) {
              missing = nm;
              cap_missing = nc;
            }
          }
          if (nmissing < cap_missing) {
            missing[nmissing].pid = start_pid;
            missing[nmissing].ppid = start_ppid;
            snprintf(missing[nmissing].prog, sizeof(missing[nmissing].prog), "%s", start_prog);
            nmissing++;
          } else {
            ts->any_missing_done = true; /* out of memory: as before */
          }
        }

        char rpath[1280], dvpath[1280], ovpath[1280];
        snprintf(rpath, sizeof(rpath), "%s/ev-%s.reached", tdir, inst);
        snprintf(dvpath, sizeof(dvpath), "%s/ev-%s.diverged", tdir, inst);
        snprintf(ovpath, sizeof(ovpath), "%s/ev-%s.overflow", tdir, inst);
        int ev_r = check_event_file(rpath, "R\n");
        int ev_d = check_event_file(dvpath, "D\n");
        int ev_o = check_event_file(ovpath, "O\n");
        if (ev_r == 1) ts->any_reached_event = true;
        else if (ev_r < 0) ts->any_corrupt_done = true;
        if (ev_d == 1) ts->any_diverged_event = true;
        else if (ev_d < 0) ts->any_corrupt_done = true;
        if (ev_o == 1) ts->any_overflow_event = true;
        else if (ev_o < 0) ts->any_corrupt_done = true;
      }
    }
  }
  closedir(d);
  /* A process another traced process started (a test program that execs the program it tests and
     stops it with a signal) is no worse off than a fork child: its reached and diverged events are
     written as they happen, and the baseline shortcuts are turned off. One the test command started
     itself (its parent is no traced process) leaves the trace incomplete. */
  for (size_t i = 0; i < nmissing; i++) {
    bool child_of_traced = false;
    for (size_t k = 0; k < npids && !child_of_traced; k++) {
      child_of_traced = missing[i].ppid > 1 && pids[k] == missing[i].ppid && pids[k] != missing[i].pid;
    }
    if (child_of_traced) {
      ts->any_missing_fork_done = true;
      ts->missing_fork_done_count++;
      ts->missing_exec_done_count++;
    } else {
      if (!ts->any_missing_done) {
        ts->missing_done_pid = missing[i].pid;
        snprintf(ts->missing_done_prog, sizeof(ts->missing_done_prog), "%s", missing[i].prog);
      }
      ts->any_missing_done = true;
    }
  }
  free(pids);
  free(missing);
}

/* Load finalized link-time manifests matching expected_build_id from <workdir>/manifests/ */
static int load_manifests(const char *workdir, uint64_t expected_build_id,
                          uint64_t *out_build_id, tmt_site_list *out_sites,
                          bool *out_mismatch, int *out_manifest_count) {
  if (out_manifest_count) *out_manifest_count = 0;
  char mdir[1024];
  snprintf(mdir, sizeof(mdir), "%s/manifests", workdir);
  DIR *d = opendir(mdir);
  if (!d) return -1;

  *out_build_id = expected_build_id;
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
    bool valid_manifest = false;
    bool file_mismatch = false;
    uint64_t file_bid = 0;
    tmt_site_list file_sites = {0};
    char *line = buf;
    while (line && *line) {
      char *eol = strchr(line, '\n');
      if (eol) *eol = '\0';
      if (strncmp(line, "MANIFEST\t", 9) == 0) {
        unsigned long long bid = 0;
        if (sscanf(line + 9, "%llx", &bid) == 1 && bid != 0) {
          file_bid = (uint64_t)bid;
          if (expected_build_id == 0 || file_bid == expected_build_id) {
            valid_manifest = true;
          }
        }
      } else if (strncmp(line, "MISMATCH\t", 9) == 0) {
        file_mismatch = true;
      } else if (strncmp(line, "SITE\t", 5) == 0 || strncmp(line, "SITE2\t", 6) == 0) {
        /* SITE2 (0.4.0+) carries the site's tmt:ignore directives (a spec, see util.c) in place of
           the reason */
        bool v2 = line[4] == '2';
        const char *fields = line + (v2 ? 6 : 5);
        tmt_site s;
        memset(&s, 0, sizeof(s));
        unsigned sid, rule, dom, op, so, eo, oso, oeo, lso, leo, rso, reo, ln, cl, occ, pe, rc, isu;
        unsigned long long rconst = 0;
        char file[512] = {0}, fn[128] = {0}, expr[256] = {0}, ign[TMT_IGNORE_SPEC_LEN] = {0}, alt[64] = {0}, why[64] = {0};
        int n;
        if (v2) {
          n = sscanf(fields,
            "%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llx\t%511[^\t]\t%127[^\t]\t%255[^\t]\t%255[^\t\n]\t%u\t%u\t%63[^\t\n]\t%63[^\t\n]\t%64[0123456789abcdef]",
            &sid, &rule, &dom, &op, &so, &eo, &oso, &oeo, &lso, &leo, &rso, &reo, &ln, &cl, &occ,
            &pe, &rc, &isu, &rconst, file, fn, expr, ign, &s.format_min, &s.format_max, alt, why, s.source_sha256);
          if (n != 28 || strlen(s.source_sha256) != 64) s.source_sha256[0] = 0;
          if (n < 25 || s.format_min > s.format_max) s.format_min = s.format_max = 0;
          if (n >= 26 && strcmp(alt, "-") != 0) snprintf(s.alt_text, sizeof(s.alt_text), "%s", alt);
          if (n >= 27 && strcmp(why, "-") != 0) snprintf(s.skip_reason, sizeof(s.skip_reason), "%s", why);
        } else {
          /* Before 0.4.0: a reason other than "-" ignored every mutant of the site */
          n = sscanf(fields,
            "%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llx\t%511[^\t]\t%127[^\t]\t%255[^\t]\t%127[^\n]",
            &sid, &rule, &dom, &op, &so, &eo, &oso, &oeo, &lso, &leo, &rso, &reo, &ln, &cl, &occ,
            &pe, &rc, &isu, &rconst, file, fn, expr, ign);
          /* any reason ignored every mutant of the site: the same as a bare directive */
          if (n >= 23 && strcmp(ign, "-") != 0) {
            char item[TMT_IGNORE_SPEC_LEN] = "";
            (void)tmt_ignore_spec_append_all(item, sizeof(item), ign);
            snprintf(ign, sizeof(ign), "%s", item);
          }
        }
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
            snprintf(s.ignore_spec, sizeof(s.ignore_spec), "%s", ign);
            char reason[128];
            if (tmt_ignore_spec_covers_all(s.ignore_spec, s.col, reason)) {
              s.ignored = 1;
              snprintf(s.ignore_reason, sizeof(s.ignore_reason), "%s", reason);
            }
          }
          tmt_site_list_push(&file_sites, &s);
        }
      }
      line = eol ? eol + 1 : NULL;
    }
    if (valid_manifest) {
      *out_build_id = file_bid;
      if (file_mismatch) *out_mismatch = true;
      for (size_t j = 0; j < file_sites.count; j++) {
        bool dup = false;
        for (size_t k = 0; k < out_sites->count; k++) {
          if (out_sites->items[k].site_id == file_sites.items[j].site_id) { dup = true; break; }
        }
        if (!dup) tmt_site_list_push(out_sites, &file_sites.items[j]);
      }
      if (out_manifest_count) (*out_manifest_count)++;
    }
    tmt_site_list_free(&file_sites);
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

static void set_witness(tmt_mutant *m, const char *value) {
  if (m->format_max) {
    uint64_t n = strtoull(value, NULL, 10);
    if (value[0] == '-' || n < m->format_min || n > m->format_max) {
      snprintf(m->witness, sizeof(m->witness), "lhs == %s is outside snprintf success range [%u, %u]",
               value, m->format_min, m->format_max);
      return;
    }
  }
  snprintf(m->witness, sizeof(m->witness), "add input where lhs == %s", value);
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
      /* Prefer the packaged runtime for an installed binary. */
      char cand[1280];
      struct stat st;
      snprintf(cand, sizeof(cand), "%s/../share/targeted-mutation-c/runtime/tmt_c_rt.h", bin_dir);
      if (stat(cand, &st) == 0) {
        snprintf(rt_dir, 1024, "%s/../share/targeted-mutation-c/runtime", bin_dir);
        return;
      }
      snprintf(cand, sizeof(cand), "%s/../src/runtime/tmt_c_rt.h", bin_dir);
      if (stat(cand, &st) == 0) {
        snprintf(rt_dir, 1024, "%s/../src/runtime", bin_dir);
      } else {
        snprintf(rt_dir, 1024, "%s/runtime", bin_dir);
      }
    }
  }
}

/* Append a verdict to the checkpoint. A failure is reported once, even with --quiet: a resumed run
   would redo the mutants it lost. */
static void record_checkpoint(const char *path, const char *fp, const tmt_mutant *m) {
  static atomic_bool warned = false;
  if (fp && fp[0] && tmt_checkpoint_append(path, fp, m) != 0 && !atomic_exchange(&warned, true)) {
    fprintf(stderr,
            "targeted-mutation-c: warning: could not write to the checkpoint '%s'; a resumed run will re-run "
            "the mutants it misses\n",
            path);
  }
}

static double replay_timeout(double configured_sec, double baseline_sec) {
  return configured_sec > 0 ? fmax(5.0, configured_sec) : 5.0 + 5.0 * baseline_sec;
}

/* A mutant the tests did not catch (test-file mutants excluded: they change the tests, not the code) */
static bool is_code_survivor(const tmt_mutant *m) {
  return m->verdict == TMT_V_INPUT_GAP || m->verdict == TMT_V_ASSERTION_GAP ||
         m->verdict == TMT_V_PROBED_SURVIVOR || m->verdict == TMT_V_SOURCE_SURVIVOR;
}

/* A mutant on a bound expression that could read or write out of bounds */
static bool is_oob_suspect_candidate(const tmt_mutant *m) {
  bool bound_rule = m->rule == TMT_RULE_CMP_BOUNDARY || m->rule == TMT_RULE_CMP_MARGIN ||
                    m->rule == TMT_RULE_INT_THRESHOLD;
  return bound_rule && tmt_expr_mentions_bound(m->original);
}

static void wp_init_progress_cond(pthread_cond_t *cond, bool *out_monotonic);
static void format_duration_eta(double sec, char *out, size_t cap);

enum { SANITIZER_REPLAY_WINDOW = 8 };

static void progress_wait(pthread_cond_t *cond, pthread_mutex_t *mu, bool monotonic, double remain) {
  struct timespec ts;
#ifdef __APPLE__
  (void)monotonic;
  /* Use monotonic relative wait on macOS so wall-clock jumps never stall heartbeats */
  ts.tv_sec = (time_t)remain;
  ts.tv_nsec = (long)((remain - (double)ts.tv_sec) * 1e9);
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  (void)pthread_cond_timedwait_relative_np(cond, mu, &ts);
#else
  clock_gettime(monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
  time_t add_sec = (time_t)remain;
  long add_nsec = (long)((remain - (double)add_sec) * 1e9);
  ts.tv_sec += add_sec;
  ts.tv_nsec += add_nsec;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  (void)pthread_cond_timedwait(cond, mu, &ts);
#endif
}

typedef struct sanitizer_pool_s {
  const tmt_config *cfg;
  const char *abs_proj;
  const char *workdir;
  tmt_mutant_list *mutants;
  const size_t *todo;
  char (*forms)[256]; /* the source to rebuild in place of the replacement, or "" */
  size_t todo_count;
  double timeout;
  pthread_mutex_t mu;
  size_t next;
  uint32_t *verdicts;
  char (*evidence)[32];
  pthread_cond_t progress_cond;
  bool monotonic, stop, confirming;
  double start, interval;
  size_t completed, running, pending, killed, inconclusive;
  int jobs;
  double recent[SANITIZER_REPLAY_WINDOW];
  size_t done_samples;
} sanitizer_pool;

static void *sanitizer_monitor(void *arg) {
  sanitizer_pool *p = arg;
  double last = p->start;
  uint64_t emitted = 0;
  pthread_mutex_lock(&p->mu);
  for (;;) {
    double now = tmt_now_sec();
    if (!p->stop && now - last < p->interval) {
      progress_wait(&p->progress_cond, &p->mu, p->monotonic, p->interval - (now - last));
      continue;
    }
    bool stop = p->stop;
    char line[384] = "";
    if (tmt_progress_should_emit(false, false, p->completed, p->todo_count, now - last, p->interval, emitted)) {
      char elapsed_buf[64];
      format_duration_eta(now - p->start, elapsed_buf, sizeof(elapsed_buf));
      char eta_buf[96] = "";
      size_t count = p->done_samples < SANITIZER_REPLAY_WINDOW ? p->done_samples : SANITIZER_REPLAY_WINDOW;
      if (count > 0 && p->completed < p->todo_count) {
        double sum = 0.0;
        for (size_t i = 0; i < count; i++) sum += p->recent[i];
        size_t remaining = p->todo_count - p->completed;
        size_t serial_rem = p->confirming ? remaining : p->pending;
        size_t parallel_rem = p->confirming ? 0 : (remaining > p->pending ? remaining - p->pending : 0);
        int eff_jobs = p->jobs > 0 ? p->jobs : 1;
        size_t parallel_batches = parallel_rem > 0 ? 1 + (parallel_rem - 1) / (size_t)eff_jobs : 0;
        char dur[64];
        format_duration_eta((sum / (double)count) * (double)(parallel_batches + serial_rem), dur, sizeof(dur));
        snprintf(eta_buf, sizeof(eta_buf), " ETA ~%s", dur);
      }
      snprintf(line, sizeof(line),
               "[tmtc] sanitizer-progress %zu/%zu killed=%zu inconclusive=%zu running=%zu waiting=%zu elapsed=%s%s%s\n",
               p->completed, p->todo_count, p->killed, p->inconclusive, p->running,
               p->todo_count - p->completed - p->running, elapsed_buf, eta_buf,
               p->confirming ? " confirming" : "");
      emitted++;
      last = now;
    }
    pthread_mutex_unlock(&p->mu);
    if (*line) {
      fputs(line, stderr);
      fflush(stderr);
    }
    if (stop) return NULL;
    pthread_mutex_lock(&p->mu);
  }
}

/* The initial pass leaves test failures pending. Only the serial pass can confirm a kill. */
static void sanitizer_trial(sanitizer_pool *p, size_t k, bool confirm) {
  tmt_mutant *m = &p->mutants->items[p->todo[k]];
  tmt_mutant formed;
  const tmt_mutant *trial = m;
  if (p->forms[k][0]) {
    formed = *m;
    memcpy(formed.replacement, p->forms[k], sizeof(formed.replacement));
    trial = &formed;
  }
  pthread_mutex_lock(&p->mu);
  p->running++;
  p->confirming = confirm;
  pthread_mutex_unlock(&p->mu);
  char detail[256] = "";
  uint32_t v = TMT_V_ERROR;
  double t0 = tmt_now_sec();
  tmt_source_replay_mutant(p->cfg, p->abs_proj, p->workdir, 200000 + p->todo[k], p->timeout, trial, &v,
                           p->evidence[k], detail, NULL, NULL, NULL);
  double trial_sec = tmt_now_sec() - t0;
  if (trial_sec < 0.0) trial_sec = 0.0;
  uint32_t sig = 0;
  bool interrupted = tmt_runner_interrupted(&sig);
  bool pending = !confirm && v == TMT_V_KILLED;
  if (confirm && v == TMT_V_SOURCE_SURVIVOR) {
    v = TMT_V_ERROR;
    snprintf(detail, sizeof(detail), "flaky: sanitizer failure did not reproduce in isolation");
  }
  if (!interrupted && !pending) {
    p->verdicts[k] = v;
    tmt_sanitize_terminal(detail, m->sanitizer_detail, sizeof(m->sanitizer_detail));
  }
  pthread_mutex_lock(&p->mu);
  p->running--;
  if (!interrupted) {
    p->recent[p->done_samples % SANITIZER_REPLAY_WINDOW] = trial_sec;
    p->done_samples++;
    if (pending) {
      p->pending++;
    } else {
      if (confirm && p->pending > 0) p->pending--;
      p->completed++;
      if (v == TMT_V_KILLED) p->killed++;
      else if (v != TMT_V_SOURCE_SURVIVOR) p->inconclusive++;
    }
  }
  pthread_mutex_unlock(&p->mu);
}

static void *sanitizer_worker(void *arg) {
  sanitizer_pool *p = arg;
  for (;;) {
    uint32_t sig = 0;
    if (tmt_runner_interrupted(&sig)) return NULL;
    pthread_mutex_lock(&p->mu);
    size_t k = p->next < p->todo_count ? p->next++ : p->todo_count;
    pthread_mutex_unlock(&p->mu);
    if (k == p->todo_count) return NULL;
    sanitizer_trial(p, k, false);
  }
}

/* Whether the mutant's expression in its source spans a line break (true when it cannot be read) */
static bool source_rewrite_refused(const char *abs_proj, const tmt_mutant *m, const char *form);

static bool source_span_has_break(const char *abs_proj, const tmt_mutant *m) {
  char path[PATH_MAX + 600];
  snprintf(path, sizeof(path), "%s/%s", abs_proj, m->file);
  size_t len = 0;
  char *src = tmt_read_file(path, &len);
  if (!src) return true;
  bool brk = m->end_off < m->start_off || m->end_off > len;
  for (size_t k = m->start_off; !brk && k < m->end_off; k++) brk = src[k] == '\n' || src[k] == '\r';
  free(src);
  return brk;
}

/* Rebuild each survivor, then confirm failures one at a time in fresh copies. */
static void run_sanitizer_replays(tmt_config *scfg, const char *abs_proj, const char *workdir,
                                  tmt_mutant_list *mutants, double timeout, const char *ckpt_fp,
                                  tmt_stats *stats) {
  size_t *todo = (size_t *)calloc(mutants->count + 1, sizeof(size_t));
  char (*forms)[256] = (char (*)[256])calloc(mutants->count + 1, 256);
  if (!todo || !forms) {
    free(todo);
    free(forms);
    return;
  }
  size_t n = 0;
  for (size_t i = 0; i < mutants->count; i++) {
    tmt_mutant *m = &mutants->items[i];
    /* pr-revert mutants are untested-change, not survivors */
    if (!is_code_survivor(m)) continue;
    stats->sanitizer_candidates++;
    bool is_oob = is_oob_suspect_candidate(m);
    if (is_oob) stats->sanitizer_oob_suspects++;
    if (scfg->sanitizer_scope == TMT_SAN_SCOPE_OOB_SUSPECT && !is_oob) {
      m->sanitizer_result = TMT_SAN_SKIPPED;
      m->sanitizer_skip = TMT_SAN_SKIP_SCOPE;
      continue;
    }
    if (tmt_source_replay_excluded(scfg, abs_proj, workdir, m->file)) {
      /* a source left out of the copy cannot be rebuilt there */
      m->sanitizer_result = TMT_SAN_SKIPPED;
      m->sanitizer_skip = TMT_SAN_SKIP_EXCLUDED;
      continue;
    }
    if (!tmt_mutant_texts_whole(m)) {
      /* the rewrite would be refused: not a result of the sanitizer build */
      m->sanitizer_result = TMT_SAN_SKIPPED;
      m->sanitizer_skip = TMT_SAN_SKIP_LONG;
      continue;
    }
    /* A comparison-margin mutant rebuilt as a raw n + 1 / n - 1 could overflow where the probe
       keeps the original result, and the sanitizer would kill it on that overflow: it is rebuilt
       in a form that does what the probe does */
    if (m->rule == TMT_RULE_CMP_MARGIN && tmt_margin_source_form(m, forms[n], sizeof(forms[n])) != 0) {
      forms[n][0] = '\0';
      m->sanitizer_result = TMT_SAN_SKIPPED;
      m->sanitizer_skip = TMT_SAN_SKIP_MARGIN;
      continue;
    }
    /* The form is the expression on one line: over several lines, the __LINE__ it reads would
       change where the probe keeps it */
    if (m->rule == TMT_RULE_CMP_MARGIN && source_span_has_break(abs_proj, m)) {
      forms[n][0] = '\0';
      m->sanitizer_result = TMT_SAN_SKIPPED;
      m->sanitizer_skip = TMT_SAN_SKIP_MULTILINE;
      continue;
    }
    if (source_rewrite_refused(abs_proj, m, m->rule == TMT_RULE_CMP_MARGIN ? forms[n] : NULL)) {
      forms[n][0] = '\0';
      m->sanitizer_result = TMT_SAN_SKIPPED;
      m->sanitizer_skip = TMT_SAN_SKIP_REWRITE;
      continue;
    }
    todo[n++] = i;
  }
  for (size_t i = 0; i < mutants->count; i++) {
    if (mutants->items[i].sanitizer_result == TMT_SAN_SKIPPED) stats->sanitizer_skipped++;
  }
  sanitizer_pool p;
  memset(&p, 0, sizeof(p));
  scfg->sanitizer_replay = true;
  p.cfg = scfg;
  p.abs_proj = abs_proj;
  p.workdir = workdir;
  p.mutants = mutants;
  p.todo = todo;
  p.forms = forms;
  p.todo_count = n;
  p.timeout = timeout;
  p.verdicts = (uint32_t *)calloc(n + 1, sizeof(uint32_t));
  p.evidence = (char (*)[32])calloc(n + 1, 32);
  if (n > 0 && p.verdicts && p.evidence) {
    pthread_mutex_init(&p.mu, NULL);
    int jobs = scfg->sanitizer_jobs > 0 ? scfg->sanitizer_jobs : scfg->jobs;
    if (jobs < 1) jobs = 1;
    if ((size_t)jobs > n) jobs = (int)n;
    if (jobs > 64) jobs = 64;
    if (tmt_runner_shared_tmpdir_in_project(abs_proj)) jobs = 1;
    p.jobs = jobs;
    p.interval = tmt_progress_resolve_interval_sec(getenv("TMT_PROGRESS_INTERVAL_SEC"), scfg->progress);
    p.start = tmt_now_sec();
    wp_init_progress_cond(&p.progress_cond, &p.monotonic);
    pthread_t monitor;
    bool monitoring = !scfg->quiet && p.interval > 0 &&
                      pthread_create(&monitor, NULL, sanitizer_monitor, &p) == 0;
    pthread_t tids[64];
    int started = 0;
    for (int t = 1; t < jobs; t++) {
      if (pthread_create(&tids[started], NULL, sanitizer_worker, &p) == 0) started++;
    }
    sanitizer_worker(&p);
    for (int t = 0; t < started; t++) pthread_join(tids[t], NULL);
    for (size_t k = 0; k < n; k++) {
      uint32_t sig = 0;
      if (tmt_runner_interrupted(&sig)) break;
      if (p.verdicts[k] == 0) sanitizer_trial(&p, k, true);
    }
    if (monitoring) {
      pthread_mutex_lock(&p.mu);
      p.stop = true;
      pthread_cond_signal(&p.progress_cond);
      pthread_mutex_unlock(&p.mu);
      pthread_join(monitor, NULL);
    }
    pthread_cond_destroy(&p.progress_cond);
    pthread_mutex_destroy(&p.mu);

    for (size_t k = 0; k < n; k++) {
      if (p.verdicts[k] == 0) continue;
      tmt_mutant *m = &mutants->items[todo[k]];
      stats->sanitizer_replays++;
      if (p.verdicts[k] != TMT_V_KILLED) {
        /* The tests passed there, or the build failed, timed out or could not run */
        bool passed = p.verdicts[k] == TMT_V_SOURCE_SURVIVOR || p.verdicts[k] == TMT_V_UNTESTED_CHANGE;
        m->sanitizer_result = passed ? TMT_SAN_SURVIVED : TMT_SAN_INCONCLUSIVE;
        if (!passed) stats->sanitizer_inconclusive++;
        continue;
      }
      stats->sanitizer_kills++;
      snprintf(m->detail, sizeof(m->detail), "%s in the sanitizer build, which the tests survived without it (%s)",
               strcmp(p.evidence[k], "replayed-crash") == 0 ? "crashed" : "failed", tmt_verdict_name(m->verdict));
      m->verdict = TMT_V_KILLED;
      m->suppressed = 0;
      snprintf(m->evidence, sizeof(m->evidence), "sanitizer");
      snprintf(m->killed_by, sizeof(m->killed_by), "%s", scfg->test_cmd);
      m->witness[0] = '\0';
      m->interval_str[0] = '\0';
      m->timeout_evidence[0] = '\0';
      /* A later line for the same mutant wins when the checkpoint is read back */
      record_checkpoint(scfg->checkpoint_path, ckpt_fp, m);
    }
  }
  uint32_t sig = 0;
  if (tmt_runner_interrupted(&sig)) {
    stats->interrupted = true;
    stats->interrupted_code = sig;
  }
  free(p.verdicts);
  free(p.evidence);
  free(todo);
  free(forms);
}

/* Whether the source rewrite of m (in its margin form, form, when given) is refused: nothing a
   rebuild of it would show */
static bool source_rewrite_refused(const char *abs_proj, const tmt_mutant *m, const char *form) {
  char path[PATH_MAX];
  int pn = snprintf(path, sizeof(path), "%s/%s", abs_proj, m->file);
  if (pn <= 0 || (size_t)pn >= sizeof(path)) return true;
  size_t len = 0;
  char *src = tmt_read_file(path, &len);
  if (!src) return false; /* the rebuild reports what is wrong with the file */
  tmt_mutant tried = *m;
  if (form) snprintf(tried.replacement, sizeof(tried.replacement), "%s", form);
  char *out = NULL;
  size_t out_len = 0;
  bool refused = tmt_apply_single_source_mutant(src, len, &tried, &out, &out_len) != 0;
  free(out);
  free(src);
  return refused;
}

/* A mutant the sanitizer build may re-run (see run_sanitizer_replays): a survivor, or a pending
   mutant that may become one, of a source the copy holds */
static bool sanitizer_may_rerun(const tmt_config *scfg, const char *abs_proj, const char *workdir,
                                const tmt_mutant *m) {
  if (m->rule == TMT_RULE_PR_REVERT) return false;
  if (m->verdict != 0 && !is_code_survivor(m)) return false;
  if (scfg->sanitizer_scope == TMT_SAN_SCOPE_OOB_SUSPECT && !is_oob_suspect_candidate(m)) return false;
  if (!tmt_mutant_texts_whole(m)) return false;
  char form[256];
  if (m->rule == TMT_RULE_CMP_MARGIN && tmt_margin_source_form(m, form, sizeof(form)) != 0) return false;
  /* as run_sanitizer_replays skips it */
  if (m->rule == TMT_RULE_CMP_MARGIN && source_span_has_break(abs_proj, m)) return false;
  if (source_rewrite_refused(abs_proj, m, m->rule == TMT_RULE_CMP_MARGIN ? form : NULL)) return false;
  return !tmt_source_replay_excluded(scfg, abs_proj, workdir, m->file);
}

/* Proofs are independent of the ordinary verdict saved in the checkpoint. Always rerun
   them on resume, so a changed proof or harness cannot inherit an earlier kill. */
static void run_proofs(const tmt_config *cfg, const char *abs_proj, const char *workdir,
                       tmt_mutant_list *mutants, tmt_stats *stats) {
  const char *checked_file = NULL;
  uint32_t sig = 0;
  for (size_t i = 0; i < mutants->count && !tmt_runner_interrupted(&sig); i++) {
    tmt_mutant *m = &mutants->items[i];
    if (!is_code_survivor(m) || !is_oob_suspect_candidate(m)) continue;
    tmt_mutant trial = *m;
    if (tmt_source_replay_excluded(cfg, abs_proj, workdir, m->file) ||
        (m->rule == TMT_RULE_CMP_MARGIN &&
         (tmt_margin_source_form(m, trial.replacement, sizeof(trial.replacement)) != 0 ||
          source_span_has_break(abs_proj, m))) ||
        source_rewrite_refused(abs_proj, m, trial.replacement)) {
      stats->proof_skipped++;
      continue;
    }
    char detail[256] = "";
    if (!checked_file || strcmp(checked_file, m->file) != 0) {
      if (tmt_proof_trial(cfg, abs_proj, workdir, m, true, detail) != TMT_PROOF_PASS) {
        if (tmt_runner_interrupted(&sig)) break;
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "proof failed on unmutated sources: %s", detail);
        return;
      }
      checked_file = m->file;
    }
    if (tmt_runner_interrupted(&sig)) break;
    stats->proof_replays++;
    tmt_proof_result result = tmt_proof_trial(cfg, abs_proj, workdir, &trial, false, detail);
    if (result == TMT_PROOF_PASS) continue;
    if (tmt_runner_interrupted(&sig)) break;
    if (result == TMT_PROOF_FAIL) {
      result = tmt_proof_trial(cfg, abs_proj, workdir, &trial, false, detail);
      if (tmt_runner_interrupted(&sig)) break;
      if (result == TMT_PROOF_FAIL) {
        stats->proof_kills++;
        m->proof_without_reach = m->verdict == TMT_V_SOURCE_SURVIVOR;
        m->verdict = TMT_V_KILLED;
        m->suppressed = 0;
        snprintf(m->evidence, sizeof(m->evidence), "proof");
        snprintf(m->detail, sizeof(m->detail), "proof counterexample confirmed twice (exit=%d)", cfg->proof_failure_exit);
        snprintf(m->killed_by, sizeof(m->killed_by), "%s", cfg->proof_cmd);
        m->witness[0] = m->interval_str[0] = m->timeout_evidence[0] = 0;
        continue;
      }
    }
    stats->proof_inconclusive++;
    snprintf(m->detail, sizeof(m->detail), "proof inconclusive: %.230s", detail);
  }
  if (tmt_runner_interrupted(&sig)) {
    stats->interrupted = true;
    stats->interrupted_code = sig;
  }
}

/* A mutant --audit may rebuild from source (step 5b): a probed one, killed or survived, or one
   still to be probed; not a pr-revert mutant or a sanitizer kill */
static bool audit_may_rebuild(const tmt_config *cfg, const char *abs_proj, const char *workdir, const tmt_mutant *m) {
  if (!strcmp(m->evidence, "prior-report")) return false;
  if (cfg->audit_count <= 0 || !cfg->test_cmd[0] || !m->probe_eligible || m->rule == TMT_RULE_PR_REVERT) return false;
  if (strcmp(m->evidence, "sanitizer") == 0) return false;
  if (!tmt_mutant_texts_whole(m)) return false; /* the rewrite would be refused */
  /* a comparison-margin mutant is rebuilt in its guarded form, on one line (as the audit loop) */
  char form[256];
  if (m->rule == TMT_RULE_CMP_MARGIN &&
      (tmt_margin_source_form(m, form, sizeof(form)) != 0 || source_span_has_break(abs_proj, m))) {
    return false;
  }
  if (source_rewrite_refused(abs_proj, m, m->rule == TMT_RULE_CMP_MARGIN ? form : NULL)) return false;
  /* a source left out of the copies cannot be rebuilt there: its probe verdict stands */
  if (tmt_source_replay_excluded(cfg, abs_proj, workdir, m->file)) return false;
  return m->verdict == 0 || m->verdict == TMT_V_KILLED || m->verdict == TMT_V_INPUT_GAP ||
         m->verdict == TMT_V_ASSERTION_GAP || m->verdict == TMT_V_PROBED_SURVIVOR;
}

/* source_replay.c: the state copies are made of, and the marker of instrumented code in a binary */
bool tmt_file_holds_instrumented_code(const char *path);
const char *tmt_source_replay_take_snapshot(const tmt_config *cfg, const char *abs_proj, const char *workdir);
void tmt_source_replay_drop_snapshot(void);

/* A mutant whose source a build copy may rewrite: one replayed from source, or one --audit may
   rebuild */
static bool copy_may_rewrite(const tmt_config *cfg, const char *abs_proj, const char *workdir, bool source_only,
                             const tmt_mutant *m) {
  bool audited = audit_may_rebuild(cfg, abs_proj, workdir, m);
  bool replayed = m->verdict == 0 && (!m->probe_eligible || source_only || m->rule == TMT_RULE_PR_REVERT);
  return (audited || replayed) && !tmt_source_replay_excluded(cfg, abs_proj, workdir, m->file);
}

/* The distinct sources of the mutants keep() accepts, for an incremental build to recompile (NULL
   when out of memory) */
static const char **touch_list(const tmt_mutant_list *mutants, size_t *count,
                               bool (*keep)(const void *ctx, const tmt_mutant *m), const void *ctx) {
  const char **touch = (const char **)calloc(mutants->count + 1, sizeof(char *));
  size_t n = 0;
  for (size_t j = 0; touch && j < mutants->count; j++) {
    const tmt_mutant *m = &mutants->items[j];
    if (!keep(ctx, m)) continue;
    bool seen = false;
    for (size_t k = 0; k < n && !seen; k++) seen = strcmp(touch[k], m->file) == 0;
    if (!seen) touch[n++] = m->file;
  }
  *count = n;
  return touch;
}

typedef struct {
  const tmt_config *cfg;
  const char *abs_proj;
  const char *workdir;
  bool source_only;
} copy_ctx;

static bool keep_copy(const void *ctx, const tmt_mutant *m) {
  const copy_ctx *c = (const copy_ctx *)ctx;
  return copy_may_rewrite(c->cfg, c->abs_proj, c->workdir, c->source_only, m);
}

static bool keep_sanitizer(const void *ctx, const tmt_mutant *m) {
  const copy_ctx *c = (const copy_ctx *)ctx;
  return sanitizer_may_rerun(c->cfg, c->abs_proj, c->workdir, m);
}

/* No build copy can judge a mutant: those that need one get no verdict */
static void refuse_copies(tmt_mutant_list *mutants, const copy_ctx *ctx, bool timed_out, const char *why) {
  for (size_t i = 0; i < mutants->count; i++) {
    tmt_mutant *m = &mutants->items[i];
    if (m->verdict != 0 || (m->probe_eligible && !ctx->source_only && m->rule != TMT_RULE_PR_REVERT)) continue;
    m->verdict = timed_out ? TMT_V_TIMEOUT : TMT_V_ERROR;
    snprintf(m->evidence, sizeof(m->evidence), "source-replay");
    snprintf(m->detail, sizeof(m->detail), "not judged: %.235s", why);
  }
}

/* A surviving bound on an index or a length: worth a sanitizer run when there was none */
/* The mutant's expression as its source has it (line breaks kept: a line comment in it ends where
   its line does), or the record when the source cannot be read */
/* A review hint only: at equality the two arms of a simple integer clamp
   appear to agree. Macros, volatile reads and conversions still need review. */
static bool clamp_hint(const tmt_mutant *m, const char *expr) {
  if (m->dom < TMT_DOM_I32 || m->dom > TMT_DOM_U64 ||
      (m->rule != TMT_RULE_CMP_BOUNDARY && m->rule != TMT_RULE_INT_THRESHOLD)) return false;
  if (m->rule == TMT_RULE_CMP_BOUNDARY) {
    char a[128], b[128], u[128], x[128], y[128], v[128], z[128], w[128], cmp;
    int end = 0;
#define IDENT "%127[a-zA-Z_0-9]"
    if (sscanf(expr, " " IDENT " %c " IDENT " ? " IDENT " ? " IDENT " : " IDENT
               " : " IDENT " ? " IDENT " : " IDENT " ;%n",
               a, &cmp, b, u, x, y, v, z, w, &end) == 9 && end &&
        (cmp == '<' || cmp == '>') && !isdigit((unsigned char)a[0]) &&
        !isdigit((unsigned char)b[0]) && !isdigit((unsigned char)u[0]) &&
        !strcmp(u, v) && !strcmp(a, y) && !strcmp(a, z) && !strcmp(b, x) && !strcmp(b, w))
      return true;
#undef IDENT
  }
  char name[128], other[128], bound[11], arm[11], op;
  int offset = 0;
  if (sscanf(expr, " %127[a-zA-Z_0-9] %c %10[0-9] ? %10[0-9]%n", name, &op, bound, arm, &offset) != 4 ||
      (op != '>' && op != '<') || (name[0] >= '0' && name[0] <= '9') ||
      bound[0] == '0' || strcmp(bound, arm) != 0) return false;
  const char *p = expr + offset;
  if (*p == 'U' || *p == 'u') p++;
  if (sscanf(p, " : (size_t) %127[a-zA-Z_0-9] %n", other, &offset) != 1 &&
      sscanf(p, " : %127[a-zA-Z_0-9] %n", other, &offset) != 1) return false;
  if (p[offset] != ';' || strcmp(name, other) != 0) return false;
  uint64_t k = strtoull(bound, NULL, 10);
  return k < INT32_MAX && (m->rule == TMT_RULE_CMP_BOUNDARY ||
                          m->param_u64 == (op == '>' ? k - 1 : k + 1));
}

static void expression_text(const char *abs_proj, tmt_mutant *m, char *out, size_t cap) {
  snprintf(out, cap, "%s", m->original);
  if (!abs_proj) return;
  char path[PATH_MAX + 600];
  snprintf(path, sizeof(path), "%s/%s", abs_proj, m->file);
  size_t len = 0;
  char *src = tmt_read_file(path, &len);
  if (!src) return;
  if (m->start_off <= m->end_off && m->end_off <= len && (size_t)(m->end_off - m->start_off) < cap) {
    m->likely_equivalent = clamp_hint(m, src + m->start_off);
    memcpy(out, src + m->start_off, m->end_off - m->start_off);
    out[m->end_off - m->start_off] = '\0';
  }
  free(src);
}

static void mark_out_of_bounds_suspects(const char *abs_proj, tmt_mutant_list *mutants) {
  for (size_t i = 0; i < mutants->count; i++) {
    tmt_mutant *m = &mutants->items[i];
    bool bound_rule = m->rule == TMT_RULE_CMP_BOUNDARY || m->rule == TMT_RULE_CMP_MARGIN ||
                      m->rule == TMT_RULE_INT_THRESHOLD;
    m->oob_suspect = is_code_survivor(m) && is_oob_suspect_candidate(m);
    /* A guard against a huge limit (SIZE_MAX - k, 1 TiB): only an input at the limit tells it apart */
    if (is_code_survivor(m) && bound_rule) {
      char text[1024];
      expression_text(abs_proj, m, text, sizeof(text));
      m->limit_suspect = tmt_expr_mentions_limit(text);
    } else {
      m->limit_suspect = false;
    }
  }
}

static void compute_stats(const tmt_mutant_list *mutants, tmt_stats *stats) {
  stats->total_mutants = (uint32_t)mutants->count;
  stats->killed = 0;
  stats->survived = 0;
  stats->reached_evidence = 0;
  stats->reported_gaps = 0;
  stats->suppressed_gaps = 0;
  stats->unreached = 0;
  stats->non_viable = 0;
  stats->ignored = 0;
  stats->incomplete = 0;
  stats->timed_out = 0;
  stats->unevaluated = 0;
  uint32_t total_san_kills = 0;

  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    /* Count final findings, including resumed results and merged copies. */
    if (m->verdict == TMT_V_TIMEOUT || strcmp(m->evidence, "timeout-killed") == 0) stats->timed_out++;
    switch (m->verdict) {
      case TMT_V_KILLED:
        stats->killed++;
        if (strcmp(m->evidence, "sanitizer") == 0) total_san_kills++;
        /* Source-replay timeout-killed has empty timeout_evidence (no proof target code was reached) */
        if (strcmp(m->evidence, "prior-report") && !m->proof_without_reach && !(strcmp(m->evidence, "timeout-killed") == 0 && m->timeout_evidence[0] == '\0')) {
          stats->reached_evidence++;
        }
        break;
      case TMT_V_INPUT_GAP:
      case TMT_V_ASSERTION_GAP:
      case TMT_V_PROBED_SURVIVOR:
      case TMT_V_WEAKENED_TEST:
        stats->survived++;
        stats->reached_evidence++;
        if (m->suppressed) stats->suppressed_gaps++;
        else stats->reported_gaps++;
        break;
      case TMT_V_SOURCE_SURVIVOR:
      case TMT_V_UNTESTED_CHANGE:
        /* Source-replay survivors do not prove the target code was executed */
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
        if (!stats->diagnostic_complete) stats->incomplete++;
        break;
      default:
        stats->incomplete++;
        break;
    }
  }
  stats->sanitizer_prior_kills = total_san_kills > stats->sanitizer_kills
                                     ? total_san_kills - stats->sanitizer_kills
                                     : 0;
}

#define COLLECT_ALL_C_AND_H  1
#define COLLECT_HEADERS_ONLY 2
#define COLLECT_C_ONLY       3

typedef struct target_file_s {
  char abs_path[PATH_MAX];
  char rel_path[512];
} target_file;

typedef struct target_file_list_s {
  target_file *items;
  size_t count;
  size_t cap;
} target_file_list;

static void tfl_free(target_file_list *list) {
  free(list->items);
  memset(list, 0, sizeof(*list));
}

static bool tfl_contains(const target_file_list *list, const char *rel_path) {
  for (size_t i = 0; i < list->count; i++) {
    if (strcmp(list->items[i].rel_path, rel_path) == 0) return true;
  }
  return false;
}

static int tfl_push_raw(target_file_list *list, const char *abs_path, const char *rel_path) {
  if (list->count >= list->cap) {
    size_t ncap = list->cap ? list->cap * 2 : 16;
    target_file *p = (target_file *)realloc(list->items, ncap * sizeof(target_file));
    if (!p) return -1;
    list->items = p;
    list->cap = ncap;
  }
  snprintf(list->items[list->count].abs_path, sizeof(list->items[list->count].abs_path), "%s", abs_path);
  snprintf(list->items[list->count].rel_path, sizeof(list->items[list->count].rel_path), "%s", rel_path);
  list->count++;
  return 0;
}

static int tfl_push_unique(target_file_list *list, const char *abs_path, const char *rel_path) {
  if (tfl_contains(list, rel_path)) return 0;
  return tfl_push_raw(list, abs_path, rel_path);
}

static int cmp_target_file(const void *a, const void *b) {
  const target_file *fa = (const target_file *)a;
  const target_file *fb = (const target_file *)b;
  return strcmp(fa->rel_path, fb->rel_path);
}

static const char *strip_dot_slash(const char *p) {
  while (p[0] == '.' && p[1] == '/') p += 2;
  return p;
}

static bool has_suffix(const char *s, const char *suf) {
  size_t ls = strlen(s), lf = strlen(suf);
  return ls > lf && strcmp(s + ls - lf, suf) == 0;
}

/* CMake runs these checks only while configuring. The ABI source can live outside the project
   long after the temporary working directory in its compile arguments has disappeared. */
static bool cmake_configure_probe(const tmt_header_context *ctx) {
  return tmt_cmake_probe(strstr(ctx->directory, "/CMakeFiles/CMakeScratch/TryCompile-") != NULL,
                         has_suffix(ctx->directory, "/CMakeFiles/CMakeTmp"),
                         strstr(ctx->directory, "/CMakeFiles/") != NULL,
                         has_suffix(ctx->directory, "/CompilerIdC"), has_suffix(ctx->source, "/CMakeCCompilerId.c"),
                         has_suffix(ctx->directory, "/CompilerIdCXX"), has_suffix(ctx->source, "/CMakeCXXCompilerId.cpp"));
}

static bool is_header_ext(const char *path) {
  return has_suffix(path, ".h") || has_suffix(path, ".hh") ||
         has_suffix(path, ".hpp") || has_suffix(path, ".hxx") ||
         has_suffix(path, ".inl") || has_suffix(path, ".inc");
}

static bool is_c_or_header_ext(const char *path, int ext_mode) {
  if (ext_mode == COLLECT_HEADERS_ONLY) return is_header_ext(path);
  if (ext_mode == COLLECT_C_ONLY) return has_suffix(path, ".c");
  return has_suffix(path, ".c") || is_header_ext(path);
}

static bool is_glob_pattern(const char *p) {
  return strchr(p, '*') != NULL || strchr(p, '?') != NULL || strchr(p, '[') != NULL;
}

/* --since found no added line: nothing to mutate (with no target path, the include sentinel; with
   target paths, the one range that holds no line) */
static bool is_empty_since_sentinel(const tmt_config *cfg) {
  if (cfg->include_count == 1 && strcmp(cfg->include_globs[0], "__tmt_empty_since_diff__") == 0) return true;
  return cfg->since_rev[0] && cfg->line_range_count == 1 &&
         strcmp(cfg->line_ranges[0].path, "__tmt_empty_since_diff__") == 0;
}

static bool should_skip_dir_at(const char *cur_dir, const char *name, int depth) {
  (void)cur_dir;
  if (depth == 0) {
    return strcmp(name, ".git") == 0 || strcmp(name, ".worktree") == 0 ||
           strcmp(name, ".tmt-c-work") == 0 || strcmp(name, "node_modules") == 0;
  }
  return false;
}

static bool matches_exclude(const tmt_config *cfg, const char *abs_proj, const char *rel_path) {
  for (int i = 0; i < cfg->exclude_count; i++) {
    if (tmt_path_matches_pattern(abs_proj, cfg->exclude_globs[i], rel_path)) return true;
  }
  return false;
}

static bool matches_any_pattern(const char *abs_proj, const char *const *patterns, int n_patterns, const char *rel_path) {
  if (n_patterns == 0) return true;
  for (int i = 0; i < n_patterns; i++) {
    if (tmt_path_matches_pattern(abs_proj, patterns[i], rel_path)) return true;
  }
  return false;
}

static bool path_under_proj(const char *abs_path, const char *abs_proj, char rel_out[512]) {
  size_t rlen = strlen(abs_proj);
  if (strncmp(abs_path, abs_proj, rlen) != 0) return false;
  if (abs_path[rlen] != '/' && abs_path[rlen] != '\0') return false;
  const char *rel = abs_path + rlen;
  if (*rel == '/') rel++;
  if (!rel[0]) return false;
  snprintf(rel_out, 512, "%s", rel);
  return true;
}

/* Normalize literal paths in --lines to project-relative paths matching realpath() */
static void normalize_line_ranges(tmt_config *cfg, const char *abs_proj) {
  for (int i = 0; i < cfg->line_range_count; i++) {
    tmt_line_range *r = &cfg->line_ranges[i];
    char cand[PATH_MAX];
    if (r->path[0] == '/') snprintf(cand, sizeof(cand), "%s", r->path);
    else snprintf(cand, sizeof(cand), "%s/%s", abs_proj, strip_dot_slash(r->path));
    char resolved[PATH_MAX];
    char rel[512];
    if (realpath(cand, resolved) && path_under_proj(resolved, abs_proj, rel)) {
      snprintf(r->path, sizeof(r->path), "%s", rel);
    } else if (!is_glob_pattern(r->path)) {
      const char *stripped = strip_dot_slash(r->path);
      if (stripped != r->path) {
        memmove(r->path, stripped, strlen(stripped) + 1);
      }
    }
  }
}

static int walk_project_files(const tmt_config *cfg, const char *abs_proj, const char *cur_dir,
                              const char *const *patterns, int n_patterns, int ext_mode,
                              int depth, target_file_list *out) {
  if (depth > 32) return 0;
  DIR *d = opendir(cur_dir);
  if (!d) return 0;
  struct dirent *de;
  int rc = 0;
  while (rc == 0 && (de = readdir(d)) != NULL) {
    const char *name = de->d_name;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
    if (should_skip_dir_at(cur_dir, name, depth)) continue;
    char full[PATH_MAX];
    int fn = snprintf(full, sizeof(full), "%s/%s", cur_dir, name);
    if (fn <= 0 || (size_t)fn >= sizeof(full)) continue;
    struct stat st;
    if (lstat(full, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      rc = walk_project_files(cfg, abs_proj, full, patterns, n_patterns, ext_mode, depth + 1, out);
    } else if (S_ISREG(st.st_mode)) {
      char resolved[PATH_MAX];
      char rel[512];
      if (!realpath(full, resolved) || !path_under_proj(resolved, abs_proj, rel)) continue;
      if (!is_c_or_header_ext(rel, ext_mode)) continue;
      if (matches_exclude(cfg, abs_proj, rel)) continue;
      if (matches_any_pattern(abs_proj, patterns, n_patterns, rel)) {
        rc = tfl_push_unique(out, resolved, rel);
      }
    }
  }
  closedir(d);
  return rc;
}

static int collect_target_files(const tmt_config *cfg, const char *abs_proj,
                                int ext_mode, target_file_list *out, bool *out_rejected_outside) {
  memset(out, 0, sizeof(*out));
  if (out_rejected_outside) *out_rejected_outside = false;
  const char *patterns[TMT_INCLUDE_MAX + TMT_LINE_RANGE_MAX];
  int n_patterns = 0;

  if (cfg->include_count > 0) {
    for (int i = 0; i < cfg->include_count; i++) patterns[n_patterns++] = cfg->include_globs[i];
  } else if (cfg->line_range_count > 0) {
    for (int i = 0; i < cfg->line_range_count; i++) {
      /* one pattern per file, however many ranges it has */
      bool seen = false;
      for (int k = 0; k < n_patterns && !seen; k++) seen = strcmp(patterns[k], cfg->line_ranges[i].path) == 0;
      if (!seen) patterns[n_patterns++] = cfg->line_ranges[i].path;
    }
  }

  bool need_walk = (n_patterns == 0);
  for (int i = 0; i < n_patterns; i++) {
    const char *pat = patterns[i];
    char cand[PATH_MAX];
    if (pat[0] == '/') snprintf(cand, sizeof(cand), "%s", pat);
    else snprintf(cand, sizeof(cand), "%s/%s", abs_proj, strip_dot_slash(pat));
    struct stat st;
    if (stat(cand, &st) == 0) {
      if (S_ISDIR(st.st_mode)) {
        char resolved[PATH_MAX];
        size_t rlen = strlen(abs_proj);
        if (!realpath(cand, resolved) || strncmp(resolved, abs_proj, rlen) != 0 ||
            (resolved[rlen] != '/' && resolved[rlen] != '\0')) {
          if (out_rejected_outside) *out_rejected_outside = true;
          continue;
        }
        need_walk = true;
      } else if (S_ISREG(st.st_mode)) {
        char resolved[PATH_MAX];
        char rel[512];
        if (!realpath(cand, resolved) || !path_under_proj(resolved, abs_proj, rel)) {
          if (out_rejected_outside) *out_rejected_outside = true;
          continue;
        }
        if (is_c_or_header_ext(rel, ext_mode) && !matches_exclude(cfg, abs_proj, rel)) {
          if (tfl_push_unique(out, resolved, rel) != 0) {
            tfl_free(out);
            return -1;
          }
        }
      }
      continue;
    }
    if (is_glob_pattern(pat)) {
      need_walk = true;
    }
  }

  if (need_walk) {
    if (walk_project_files(cfg, abs_proj, abs_proj, patterns, n_patterns, ext_mode, 0, out) != 0) {
      tfl_free(out);
      return -1;
    }
  }
  /* With explicit targets, both literal files and directory/glob matches must also
     match a range before we parse them on their own. Includes inside a TU are unaffected. */
  if (cfg->include_count > 0 && cfg->line_range_count > 0) {
    size_t kept = 0;
    for (size_t i = 0; i < out->count; i++) {
      for (int r = 0; r < cfg->line_range_count; r++) {
        if (!tmt_path_matches_pattern(abs_proj, cfg->line_ranges[r].path, out->items[i].rel_path)) continue;
        if (kept != i) out->items[kept] = out->items[i];
        kept++;
        break;
      }
    }
    out->count = kept;
  }
  if (out->count > 1) {
    qsort(out->items, out->count, sizeof(target_file), cmp_target_file);
  }
  return 0;
}

void tmt_selection_note(tmt_scan_summary *scan, const char *root, const char *name, const char *why) {
  char msg[PATH_MAX * 2 + 512], clean[sizeof(msg)];
  snprintf(msg, sizeof(msg), "not scanned (cwd=%s): %s%s%s: %s", root,
           name[0] == '/' ? "" : root, name[0] == '/' ? "" : "/", name, why);
  tmt_sanitize_terminal(msg, clean, sizeof(clean));
  sb_append(&scan->selection_diags, clean, strlen(clean) + 1);
}

static void explain_selection(const tmt_config *cfg, const char *root, const target_file_list *files,
                              const tmt_site_list *linked, tmt_scan_summary *scan) {
  const char *patterns[TMT_INCLUDE_MAX];
  for (int i = 0; i < cfg->include_count; i++) patterns[i] = cfg->include_globs[i];
  for (int i = 0; i < cfg->include_count + cfg->line_range_count; i++) {
    const char *name = i < cfg->include_count ? patterns[i] : cfg->line_ranges[i - cfg->include_count].path;
    if (!strcmp(name, "__tmt_empty_since_diff__")) continue;
    bool duplicate = false;
    for (int j = cfg->include_count; j < i; j++)
      if (!strcmp(name, cfg->line_ranges[j - cfg->include_count].path)) { duplicate = true; break; }
    if (duplicate) continue;
    /* A generated input may already have been removed by the build. */
    if (linked && !tfl_contains(files, name)) {
      size_t j = 0;
      for (; j < linked->count; j++) {
        const char *file = linked->items[j].file;
        if (j && !strcmp(file, linked->items[j - 1].file)) continue;
        if (tmt_path_matches_pattern(root, name, file)) break;
      }
      if (j < linked->count) continue;
    }
    char path[PATH_MAX], resolved[PATH_MAX], rel[512];
    snprintf(path, sizeof(path), "%s%s%s", name[0] == '/' ? "" : root, name[0] == '/' ? "" : "/", name);
    struct stat st;
    bool glob = is_glob_pattern(name);
    if (!glob && stat(path, &st) != 0) {
      tmt_selection_note(scan, root, name, strerror(errno));
      continue;
    }
    if (glob || S_ISDIR(st.st_mode)) {
      size_t j = 0;
      while (j < files->count && !tmt_path_matches_pattern(root, name, files->items[j].rel_path)) j++;
      if (j == files->count)
        tmt_selection_note(scan, root, name, glob ? "no matching target in selection" : "no matching target in directory");
      continue;
    }
    if (!realpath(path, resolved) || !path_under_proj(resolved, root, rel) || tfl_contains(files, rel)) continue;
    if (i >= cfg->include_count) {
      for (int j = 0; j < cfg->include_count; j++)
        if (!strcmp(name, patterns[j])) { duplicate = true; break; }
      if (duplicate) continue;
    }
    const char *why = !S_ISREG(st.st_mode) || !is_c_or_header_ext(rel, COLLECT_ALL_C_AND_H) ? "unsupported source type" :
                      matches_exclude(cfg, root, rel) ? "matched exclude pattern" :
                      !matches_any_pattern(root, patterns, cfg->include_count, rel) ? "outside include patterns" :
                      cfg->since_rev[0] ? "no added lines selected by --since" : "outside selected lines";
    tmt_selection_note(scan, root, rel, why);
  }
  if (!files->count && (!linked || !linked->count) && !scan->selection_diags.len)
    tmt_selection_note(scan, root, ".", cfg->since_rev[0] ? "no added lines selected by --since" : "no eligible source files");
  if (cfg->quiet) return;
  size_t count = 0;
  for (size_t off = 0; off < scan->selection_diags.len; count++) {
    const char *msg = scan->selection_diags.data + off;
    if (!files->count || count < 10) fprintf(stderr, "[tmtc] %s\n", msg);
    off += strlen(msg) + 1;
  }
  if (files->count && count > 10) fprintf(stderr, "[tmtc] %zu more not scanned (see scan.diagnostics)\n", count - 10);
}

/* Compare against the same source set as list, including directory, glob and --lines targets.
   An ordinary report has no other name and cannot be a target unless its real name is a source. */
int tmt_output_is_target(const tmt_config *cfg, const char *path) {
  struct stat output;
  if (stat(path, &output) || !S_ISREG(output.st_mode)) return 0;
  char resolved[PATH_MAX], root[PATH_MAX];
  if (!realpath(path, resolved)) return -1;
  if (output.st_nlink == 1 && !is_c_or_header_ext(resolved, COLLECT_ALL_C_AND_H)) return 0;
  if (!realpath(cfg->project_dir, root)) return -1;
  target_file_list files;
  if (collect_target_files(cfg, root, COLLECT_ALL_C_AND_H, &files, NULL)) return -1;
  int match = 0;
  for (size_t i = 0; !match && i < files.count; i++) {
    struct stat input;
    if (stat(files.items[i].abs_path, &input)) match = -1;
    else match = output.st_dev == input.st_dev && output.st_ino == input.st_ino;
  }
  tfl_free(&files);
  return match;
}

/* A clean scan without any sites still produces a record. Check only
   literal C targets, never infer a missing scan from an empty finding set. */
static void check_explicit_scans(const tmt_config *cfg, const char *root, const tmt_strbuf *paths,
                                 tmt_scan_summary *sum) {
  const char *patterns[TMT_INCLUDE_MAX];
  for (int i = 0; i < cfg->include_count; i++) patterns[i] = cfg->include_globs[i];
  target_file_list missing = {0};
  for (int i = 0; i < cfg->include_count + cfg->line_range_count; i++) {
    const char *name = i < cfg->include_count ? patterns[i] : cfg->line_ranges[i - cfg->include_count].path;
    if (!has_suffix(name, ".c")) continue;
    char path[PATH_MAX], resolved[PATH_MAX], rel[512];
    int n = snprintf(path, sizeof(path), "%s%s%s", name[0] == '/' ? "" : root, name[0] == '/' ? "" : "/", name);
    struct stat st;
    if (n < 0 || (size_t)n >= sizeof(path) || !realpath(path, resolved) ||
        !path_under_proj(resolved, root, rel) || stat(resolved, &st) != 0 || !S_ISREG(st.st_mode) ||
        matches_exclude(cfg, root, rel) || tfl_contains(&missing, rel)) continue;
    if (i >= cfg->include_count && !matches_any_pattern(root, patterns, cfg->include_count, rel)) continue;
    if (i < cfg->include_count && cfg->line_range_count) {
      int j = 0;
      while (j < cfg->line_range_count && !tmt_path_matches_pattern(root, cfg->line_ranges[j].path, rel)) j++;
      if (j == cfg->line_range_count) continue;
    }
    char clean[512];
    tmt_sanitize_terminal(rel, clean, sizeof(clean));
    size_t off = 0;
    while (off < paths->len && strcmp(paths->data + off, clean)) off += strlen(paths->data + off) + 1;
    if (off < paths->len) continue;
    tfl_push_raw(&missing, resolved, rel);
    if (sum->unscanned_count < 16)
      snprintf(sum->unscanned_files[sum->unscanned_count], 512, "%s", clean);
    sum->unscanned_count++;
    sb_appendf(&sum->selection_diags, "not scanned: %s (no direct scan through CC in this build)%c", clean, 0);
    if (!cfg->quiet)
      fprintf(stderr, "[tmtc] warning: not scanned: %s (no direct scan through CC in this build). "
                      "Force a rebuild or use --source-only with --parse-arg for included C files.\n", clean);
  }
  tfl_free(&missing);
}

/* Search paths use first-match precedence; options such as -D/-U and -std use the last setting. */
static bool explicit_include_path(const char *arg) {
  return strncmp(arg, "-I", 2) == 0 || strncmp(arg, "-iquote", 7) == 0 ||
         strncmp(arg, "-isystem", 8) == 0 || strncmp(arg, "-idirafter", 10) == 0;
}

static void show_header_context(const char *abs_proj, const char *rel_path,
                                const tmt_header_context *context, bool in_unit,
                                const char *const *args, int argc) {
  char file[PATH_MAX], source[PATH_MAX], clean[PATH_MAX];
  const char *source_path = context->source;
  size_t root_len = strlen(abs_proj);
  if (strncmp(source_path, abs_proj, root_len) == 0 && source_path[root_len] == '/') {
    source_path += root_len + 1;
  }
  tmt_sanitize_terminal(rel_path, file, sizeof(file));
  tmt_sanitize_terminal(source_path, source, sizeof(source));
  if (in_unit) {
    fprintf(stderr, "[tmtc] %s scans in translation unit %s (libclang argv", file, source);
  } else {
    fprintf(stderr, "[tmtc] %s inherits build arguments from %s (libclang argv", file, source);
  }
  for (int i = 0; i < argc; i++) {
    tmt_sanitize_terminal(args[i], clean, sizeof(clean));
    fprintf(stderr, " [%s]", clean);
  }
  fputs(context->reused ? "; compiled by an earlier build, output unchanged since)\n" : ")\n", stderr);
}

/* One parse of a directly scanned file, with the libclang arguments that gave it */
typedef struct {
  int rc;
  tmt_site_list sites;
  const char **args;
  int argc;
  char *dir; /* the file's directory; args points into it too */
  char (*resolved)[TMT_PARSE_ARG_RESOLVED_LEN]; /* what some of args point into */
} direct_scan;

static void direct_scan_free(direct_scan *d) {
  tmt_site_list_free(&d->sites);
  free(d->args);
  free(d->dir);
  free(d->resolved);
}

/* in_unit: parse the translation unit of context and take only the nodes of abs_path in it */
static void direct_scan_run(const tmt_config *cfg, const char *abs_proj, const char *abs_path, const char *rel_path,
                            const tmt_scan_opts *sopts, const tmt_header_context *context, bool in_unit,
                            direct_scan *d) {
  memset(d, 0, sizeof(*d));
  d->rc = -1;
  tmt_site_list *out = &d->sites;
  char dir_copy[PATH_MAX];
  snprintf(dir_copy, sizeof(dir_copy), "%s", abs_path);
  d->dir = strdup(dirname(dir_copy)); /* dirname may answer within dir_copy, which args outlives */
  if (!d->dir) return;
  const char **cc_args = malloc((4 + TMT_PARSE_ARG_MAX + (size_t)(context ? context->argc : 0)) * sizeof(*cc_args));
  if (!cc_args) return;
  d->args = cc_args;
  tmt_scan_opts scan_opts = *sopts;
  if (in_unit) scan_opts.translation_unit = context->input_path;
  int cc_argc = 0;
  if (!scan_opts.translation_unit) {
    cc_args[cc_argc++] = "-iquote";
    cc_args[cc_argc++] = d->dir;
  }
  int nparse = cfg->parse_arg_count < TMT_PARSE_ARG_MAX ? cfg->parse_arg_count : TMT_PARSE_ARG_MAX;
  char (*resolved)[TMT_PARSE_ARG_RESOLVED_LEN] =
      nparse > 0 ? malloc((size_t)nparse * sizeof(*resolved)) : NULL;
  if (nparse > 0 && !resolved) return;
  d->resolved = resolved;
  for (int i = 0; i < nparse; i++) {
    tmt_resolve_parse_arg(abs_proj, i > 0 ? cfg->parse_args[i - 1] : NULL, cfg->parse_args[i],
                          resolved[i], sizeof(resolved[i]));
  }
  bool used[TMT_PARSE_ARG_MAX] = {0};
  int inherited = 0;
  if (context) {
    for (int i = 0; i < nparse; i++) {
      int values = 0;
      (void)tmt_cc_flag_class(resolved[i], &values);
      if (explicit_include_path(resolved[i])) {
        used[i] = true;
        cc_args[cc_argc++] = resolved[i];
        if (values && i + 1 < nparse) {
          used[i + 1] = true;
          cc_args[cc_argc++] = resolved[i + 1];
        }
      }
      if (values && i + 1 < nparse) i++;
    }
    inherited = cc_argc;
    for (int i = 0; i < context->argc; i++) cc_args[cc_argc++] = context->args[i];
  }
  cc_args[cc_argc++] = "-I";
  cc_args[cc_argc++] = abs_proj;
  for (int i = 0; i < nparse; i++) {
    if (!used[i]) cc_args[cc_argc++] = resolved[i];
  }
  int rc = tmt_ast_scan_file(abs_path, rel_path, cc_args, cc_argc, &scan_opts, out);
  /* Only prune compiler flags. Preserve the working directory pair and explicit parser arguments. */
  int end = context ? inherited + context->argc : 0;
  for (int round = 0; context && rc == 0 && out->parse_errors && round < 32; round++) {
    const char **retry = malloc((size_t)cc_argc * sizeof(*retry));
    if (!retry) break;
    int n = inherited + 2;
    memcpy(retry, cc_args, (size_t)n * sizeof(*retry));
    for (int i = n; i < end; i++) {
      int values = 0;
      (void)tmt_cc_flag_class(cc_args[i], &values);
      bool drop = tmt_cc_flag_rejected(out, cc_args[i]);
      if (!drop) retry[n++] = cc_args[i];
      while (values-- > 0 && i + 1 < end) {
        i++;
        if (!drop) retry[n++] = cc_args[i];
      }
    }
    if (n == end) {
      free(retry);
      break;
    }
    memcpy(retry + n, cc_args + end, (size_t)(cc_argc - end) * sizeof(*retry));
    int count = n + cc_argc - end;
    tmt_site_list alt;
    if (tmt_ast_scan_file(abs_path, rel_path, retry, count, &scan_opts, &alt) != 0 || alt.parse_errors >= out->parse_errors) {
      tmt_site_list_free(&alt);
      free(retry);
      break;
    }
    tmt_site_list_free(out);
    *out = alt;
    free(cc_args);
    cc_args = retry;
    cc_argc = count;
    end = n;
  }
  d->rc = rc;
  d->args = cc_args;
  d->argc = cc_argc;
}

static bool same_site(const tmt_site *x, const tmt_site *y) {
  return x->start_off == y->start_off && x->end_off == y->end_off && x->rule == y->rule && x->op == y->op &&
         x->op_start_off == y->op_start_off && x->op_end_off == y->op_end_off &&
         x->lhs_start_off == y->lhs_start_off && x->lhs_end_off == y->lhs_end_off &&
         x->rhs_start_off == y->rhs_start_off && x->rhs_end_off == y->rhs_end_off && x->dom == y->dom &&
         x->is_unsigned == y->is_unsigned && x->rhs_is_const == y->rhs_is_const &&
         x->rhs_const_u64 == y->rhs_const_u64 && x->occurrence == y->occurrence &&
         x->format_min == y->format_min && x->format_max == y->format_max &&
         x->probe_eligible == y->probe_eligible && strcmp(x->skip_reason, y->skip_reason) == 0 &&
         strcmp(x->enclosing_fn, y->enclosing_fn) == 0;
}

/* Whether two scans of a file found the same sites, alike in all that mutants are made from */
static bool same_sites(const tmt_site_list *a, const tmt_site_list *b) {
  if (a->count != b->count) return false;
  for (size_t i = 0; i < a->count; i++) {
    if (!same_site(&a->items[i], &b->items[i])) return false;
  }
  return true;
}

static int scan_single_file_direct(const tmt_config *cfg, const char *abs_proj,
                                   const char *abs_path, const char *rel_path,
                                   const tmt_scan_opts *sopts, tmt_site_list *out,
                                   tmt_scan_summary *scan, const tmt_header_context *context, bool auto_since) {
  /* A file other text includes is read where the build reads it, after the declarations and macros
     that come before the #include */
  bool in_unit = context && is_header_ext(rel_path);
  direct_scan best;
  direct_scan_run(cfg, abs_proj, abs_path, rel_path, sopts, context, in_unit, &best);
  const char *ext = strrchr(rel_path, '.');
  if (in_unit && strcmp(ext, ".inc") != 0 && (best.rc != 0 || best.sites.parse_errors)) {
    /* Errors elsewhere in the unit, or --parse-arg -include giving it the same definitions twice,
       say nothing about a header that parses better on its own. Any difference in
       the sites means that its code depends on the owner, and only the unit has what the build
       compiles. A unit that stops before the header tells nothing about it */
    direct_scan alone;
    direct_scan_run(cfg, abs_proj, abs_path, rel_path, sopts, context, false, &alone);
    if (alone.rc == 0 && (best.rc != 0 || (alone.sites.parse_errors < best.sites.parse_errors &&
                                           (best.sites.fragment_absent || same_sites(&best.sites, &alone.sites))))) {
      direct_scan_free(&best);
      best = alone;
      in_unit = false;
    } else {
      direct_scan_free(&alone);
    }
  }
  if (context && !cfg->quiet) {
    show_header_context(abs_proj, rel_path, context, in_unit, best.args, best.argc);
    if (context->alternatives > 0) {
      fprintf(stderr, "[tmtc] warning: %zu other earlier compile%s with different flags could apply as well. Force a "
                      "rebuild to use this build's own\n", context->alternatives, context->alternatives == 1 ? "" : "s");
    }
  }
  if (auto_since && !context && is_header_ext(rel_path) && !has_suffix(rel_path, ".h") &&
      !cfg->fail_on_parse_error && best.rc == 0 && best.sites.count == 0 && best.sites.parse_errors > 0) {
    tmt_selection_note(scan, abs_proj, rel_path, "cannot parse without a compile context");
    if (!cfg->quiet) fprintf(stderr, "[tmtc] skipping '%s': cannot parse without a compile context\n", rel_path);
    direct_scan_free(&best);
    memset(out, 0, sizeof(*out));
    return 0;
  }
  if (best.rc == 0) tmt_scan_summary_add(scan, rel_path, &best.sites, best.args, best.argc);
  int rc = best.rc;
  *out = best.sites; /* the callers free it and read its diagnostics on failure too */
  memset(&best.sites, 0, sizeof(best.sites));
  direct_scan_free(&best);
  return rc;
}

/* First recorded tmt-cc instrumentation failure ("<file>\t<reason>"), for the incomplete-run message */
static void read_first_inst_failure(const char *workdir, char *out, size_t cap) {
  out[0] = '\0';
  char path[1280];
  snprintf(path, sizeof(path), "%s/inst-failures.log", workdir);
  size_t len = 0;
  char *buf = tmt_read_file(path, &len);
  if (!buf) return;
  char *eol = strchr(buf, '\n');
  if (eol) *eol = '\0';
  tmt_sanitize_terminal(buf, out, cap);
  free(buf);
}

static void format_unparsed_zero_sites(char *out, size_t cap, const tmt_scan_summary *scan, const char *hint) {
  snprintf(out, cap,
           "no mutation sites: libclang could not parse %u target file(s) (%u error(s)); first: %s [%s]",
           scan->parse_error_files, scan->parse_errors,
           scan->diag_count > 0 ? scan->diags[0] : "(no diagnostic text)", hint);
}

static void warn_direct_scan_diags(const tmt_site_list *sites) {
  for (uint32_t i = 0; i < sites->parse_diag_count; i++) {
    fprintf(stderr, "[tmtc]   %s\n", sites->parse_diags[i]);
  }
}

/* "failed to parse ..." message carrying the first libclang diagnostic */
static void format_parse_failure(char *out, size_t cap, const char *what, const char *rel_path,
                                 const tmt_site_list *sites) {
  snprintf(out, cap, "failed to parse %s'%s' with libclang (parse_errors=%u)%s%s",
           what, rel_path, sites->parse_errors,
           sites->parse_diag_count > 0 ? ": " : "",
           sites->parse_diag_count > 0 ? sites->parse_diags[0] : "");
}

static void format_duration_eta(double sec, char *out, size_t cap) {
  if (sec < 0.0) sec = 0.0;
  if (sec < 60.0) {
    snprintf(out, cap, "%.1fs", sec);
  } else if (sec < 3600.0) {
    int mins = (int)(sec / 60.0);
    int rem = (int)(sec - (double)mins * 60.0 + 0.5);
    if (rem >= 60) { mins++; rem = 0; }
    snprintf(out, cap, "%dm%02ds", mins, rem);
  } else {
    int hrs = (int)(sec / 3600.0);
    int mins = (int)((sec - (double)hrs * 3600.0) / 60.0 + 0.5);
    if (mins >= 60) { hrs++; mins = 0; }
    snprintf(out, cap, "%dh%02dm", hrs, mins);
  }
}

static bool source_margins_requested(const tmt_config *cfg) {
  if (!cfg->source_only && cfg->profile != TMT_PROFILE_SOURCE_ONLY) return false;
  for (int i = 0; i < cfg->only_rule_count; i++) {
    if (strcmp(cfg->only_rules[i], "comparison-margin") == 0) return true;
  }
  return false;
}

static size_t *normalize_copy_ids(tmt_mutant_list *mutants);
static void sort_mutants_by_source_position(tmt_mutant_list *mutants);

int tmt_run_list(const tmt_config *cfg_in, tmt_mutant_list *mutants, tmt_stats *stats) {
  memset(stats, 0, sizeof(*stats));
  /* Large (the target lists): kept off the stack; one run at a time */
  static tmt_config eff_cfg;
  eff_cfg = *cfg_in;
  const tmt_config *cfg = &eff_cfg;
  char abs_proj[PATH_MAX];
  if (!realpath(cfg->project_dir, abs_proj)) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "project dir not found: %s", cfg->project_dir);
    return 1;
  }
  /* --since narrows list as it narrows analyze (pr-revert candidates are analyze's alone) */
  if (eff_cfg.since_rev[0]) {
    char gerr[256] = {0};
    if (tmt_git_apply_since(&eff_cfg, abs_proj, NULL, &stats->scan, gerr, sizeof(gerr)) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s", gerr);
      return 1;
    }
  }
  normalize_line_ranges(&eff_cfg, abs_proj);

  /* Scan each matched .c / header file individually as main file (never cross-attribute included headers) */
  tmt_scan_opts sopts = {
    .project_root = abs_proj,
    .profile = cfg->profile,
    .source_only = cfg->source_only || cfg->profile == TMT_PROFILE_SOURCE_ONLY,
    .include_headers = false,
    .line_ranges = cfg->line_ranges,
    .line_range_count = cfg->line_range_count
  };

  target_file_list files;
  bool rejected_outside = false;
  if (collect_target_files(cfg, abs_proj, COLLECT_ALL_C_AND_H, &files, &rejected_outside) != 0) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory collecting target files");
    return 1;
  }
  if (rejected_outside) {
    tfl_free(&files);
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "target path escapes project root '%s'", abs_proj);
    return 1;
  }
  explain_selection(cfg, abs_proj, &files, NULL, &stats->scan);
  for (size_t i = 0; i < files.count; i++) {
    tmt_site_list sites;
    if (scan_single_file_direct(cfg, abs_proj, files.items[i].abs_path, files.items[i].rel_path, &sopts, &sites, &stats->scan, NULL,
                                cfg_in->since_rev[0] && !cfg_in->include_count) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "failed to parse '%s' with libclang", files.items[i].rel_path);
      tmt_site_list_free(&sites);
      tfl_free(&files);
      return 1;
    }
    if (sites.parse_errors > 0 && !cfg->quiet) {
      fprintf(stderr, "[tmtc] warning: '%s' had %u libclang parse diagnostic(s) during direct scan\n",
              files.items[i].rel_path, sites.parse_errors);
      warn_direct_scan_diags(&sites);
    }
    stats->total_sites += (uint32_t)sites.count;
    for (size_t k = 0; k < sites.count; k++) {
      sites.items[k].site_id = (uint32_t)k;
      tmt_expand_site_mutants(&sites.items[k], 0, cfg->profile,
                              cfg->source_only || cfg->profile == TMT_PROFILE_SOURCE_ONLY,
                              source_margins_requested(cfg), mutants);
    }
    tmt_site_list_free(&sites);
  }
  tfl_free(&files);
  /* The IDs analyze gives (--candidates-from takes this list), before any filter, as there */
  sort_mutants_by_source_position(mutants);
  size_t *ordinals = normalize_copy_ids(mutants);
  if (!ordinals && mutants->count > 0) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory normalising mutant IDs");
    return 1;
  }
  free(ordinals);
  /* --rule / --exclude-rule as analyze takes them; whether the source parsed is judged before */
  size_t scanned_mutants = mutants->count;
  size_t kept = 0;
  for (size_t i = 0; i < mutants->count; i++) {
    if (rule_filtered(cfg, mutants->items[i].rule)) {
      stats->scan.filtered_by_rule++;
      continue;
    }
    if (kept != i) mutants->items[kept] = mutants->items[i];
    kept++;
  }
  mutants->count = kept;
  stats->total_mutants = (uint32_t)mutants->count;
  (void)tmt_refuse_signal_targets(cfg, abs_proj, NULL, mutants, NULL, 0);
  for (size_t i = 0; i < mutants->count; i++) stats->ignored += mutants->items[i].verdict == TMT_V_IGNORED;
  /* Zero mutants because the source did not parse is a failure, not an empty result */
  if (scanned_mutants == 0 && stats->scan.parse_error_files > 0) {
    stats->baseline_failed = true;
    format_unparsed_zero_sites(stats->baseline_error, sizeof(stats->baseline_error), &stats->scan,
                               "list parses with only -iquote <file dir> -I <project root>; add --parse-arg -I<dir>");
    return 1;
  }
  return 0;
}

typedef struct test_file_cov_s {
  char rel_path[512];
  double baseline_sec;
  bool has_missing_fork_done;
  uint8_t reached_bits[(TMT_RT_MAX_SITES + 7u) / 8u];
} test_file_cov;

static void tfc_set_bit(test_file_cov *tfc, uint32_t sid) {
  if (sid < TMT_RT_MAX_SITES) tfc->reached_bits[sid >> 3] |= (uint8_t)(1u << (sid & 7u));
}

static bool tfc_has_bit(const test_file_cov *tfc, uint32_t sid) {
  if (sid >= TMT_RT_MAX_SITES) return false;
  return (tfc->reached_bits[sid >> 3] & (uint8_t)(1u << (sid & 7u))) != 0;
}

/* Format test_file_cmd safely via ${TMT_TEST_FILE} env var, respecting single/double quote state and multiple {file} placeholders */
static int format_test_file_cmd(const char *tmpl, tmt_strbuf *out) {
  out->len = 0;
  if (strstr(tmpl, "{file}") == NULL) {
    if (sb_append_str(out, tmpl) != 0) return -1;
    if (sb_append_str(out, " \"${TMT_TEST_FILE}\"") != 0) return -1;
    return 0;
  }
  char quote = 0;
  for (const char *p = tmpl; *p; ) {
    if (strncmp(p, "{file}", 6) == 0) {
      const char *rep = (quote == '\'') ? "'\"${TMT_TEST_FILE}\"'" :
                        (quote == '"')  ? "${TMT_TEST_FILE}" : "\"${TMT_TEST_FILE}\"";
      if (sb_append_str(out, rep) != 0) return -1;
      p += 6;
      continue;
    }
    if (*p == '\\' && quote != '\'' && p[1]) {
      if (sb_append(out, p, 2) != 0) return -1;
      p += 2;
      continue;
    }
    if (!quote && (*p == '\'' || *p == '"')) quote = *p;
    else if (quote && *p == quote) quote = 0;
    if (sb_append(out, p, 1) != 0) return -1;
    p++;
  }
  if (!out->data) {
    if (sb_append_str(out, "") != 0) return -1;
  }
  return 0;
}

static int walk_test_files(const char *abs_proj, const char *cur_dir, const tmt_config *selection,
                           int depth, target_file_list *out) {
  if (depth > 32) return 0;
  DIR *d = opendir(cur_dir);
  if (!d) return 0;
  struct dirent *de;
  int rc = 0;
  while (rc == 0 && (de = readdir(d)) != NULL) {
    const char *name = de->d_name;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
    if (should_skip_dir_at(cur_dir, name, depth)) continue;
    char full[PATH_MAX];
    int fn = snprintf(full, sizeof(full), "%s/%s", cur_dir, name);
    if (fn <= 0 || (size_t)fn >= sizeof(full)) continue;
    struct stat st;
    if (lstat(full, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      rc = walk_test_files(abs_proj, full, selection, depth + 1, out);
    } else if (S_ISREG(st.st_mode)) {
      char resolved[PATH_MAX], rel[512];
      if (!realpath(full, resolved) || !path_under_proj(resolved, abs_proj, rel)) continue;
      for (int i = 0; i < selection->test_files_count; i++) {
        if (!tmt_path_matches_pattern(abs_proj, selection->test_files_glob[i], rel)) continue;
        rc = tfl_push_unique(out, resolved, rel);
        break;
      }
    }
  }
  closedir(d);
  return rc;
}

/* The SHA-256 of the objects tmt-cc wrote in this run (the OBJ and SLICE lines of the sidecars,
   and plain-objs.log), set while the digest is computed */
static char *g_digest_built_shas = NULL;

static char *load_built_object_shas(const char *workdir, uint64_t build_id) {
  tmt_strbuf sb;
  sb_init(&sb);
  /* the objects the build compiled in this run without instrumenting them (tmt-cc records them
     with the run's build id; earlier runs in a work directory used again are not counted) */
  char plain_path[PATH_MAX];
  snprintf(plain_path, sizeof(plain_path), "%s/plain-objs.log", workdir);
  size_t pl = 0;
  char *plain = tmt_read_file(plain_path, &pl);
  char bid[17];
  snprintf(bid, sizeof(bid), "%016" PRIx64, build_id);
  for (char *line = plain; line && *line;) {
    char *eol = strchr(line, '\n');
    if (eol && eol - line == 16 + 1 + 64 && memcmp(line, bid, 16) == 0) {
      sb_append(&sb, line + 17, 64);
      sb_append(&sb, "\n", 1);
    }
    line = eol ? eol + 1 : NULL;
  }
  free(plain);
  char objs_dir[PATH_MAX];
  snprintf(objs_dir, sizeof(objs_dir), "%s/objs", workdir);
  DIR *dir = opendir(objs_dir);
  if (dir) {
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
      size_t nl = strlen(de->d_name);
      if (nl < 4 || strcmp(de->d_name + nl - 4, ".tsv") != 0) continue;
      char sc_path[PATH_MAX];
      snprintf(sc_path, sizeof(sc_path), "%s/%s", objs_dir, de->d_name);
      size_t sl = 0;
      char *sc = tmt_read_file(sc_path, &sl);
      char *t1 = sc && strncmp(sc, "OBJ\t", 4) == 0 ? strchr(sc + 4, '\t') : NULL;
      if (t1 && strlen(t1 + 1) >= 64) {
        sb_append(&sb, t1 + 1, 64);
        sb_append(&sb, "\n", 1);
        for (char *sl_line = strstr(sc, "\nSLICE\t"); sl_line; sl_line = strstr(sl_line + 1, "\nSLICE\t")) {
          if (strlen(sl_line + 7) < 64) break;
          sb_append(&sb, sl_line + 7, 64);
          sb_append(&sb, "\n", 1);
        }
      }
      free(sc);
    }
    closedir(dir);
  }
  return sb.data;
}

/* Whether bytes are what this run builds into an archive: an object tmt-cc wrote in this run, or
   an instrumented one (the marker). Other bitcode (a vendored LTO member) is an input */
/* The SHA-256 of the loose objects the walk met (a member of an archive with the same bytes is
   one of the build's own) */
static tmt_strbuf g_digest_loose_shas;

/* copy_of_loose: a member with the bytes of a loose object is a copy of the build's own. Not for
   a thin archive's member, which is that file itself: a prebuilt one (vendor/libx.a T) names
   prebuilt objects, an input */
static bool built_member_of(const char *data, size_t len, bool copy_of_loose) {
  /* an object tmt-cc wrote in the run, whatever its form (bitcode, GCC's slim LTO objects, whose
     marker is compressed) */
  if (g_digest_built_shas || g_digest_loose_shas.len) {
    char sha[65];
    tmt_sha256_hex((const uint8_t *)data, len, sha);
    if (g_digest_built_shas && strstr(g_digest_built_shas, sha) != NULL) return true;
    if (copy_of_loose && g_digest_loose_shas.len && strstr(g_digest_loose_shas.data, sha) != NULL) return true;
  }
  /* an instrumented object of an earlier build (its sidecar is gone): it carries that build's id */
  static const char part1[] = "tmt-c-", part2[] = "instrumented-tu";
  char mark[32];
  volatile size_t l1 = sizeof(part1) - 1, l2 = sizeof(part2) - 1;
  memcpy(mark, part1, l1);
  memcpy(mark + l1, part2, l2);
  size_t ml = l1 + l2;
  for (size_t i = 0; i + ml <= len; i++) {
    if (data[i] == 't' && memcmp(data + i, mark, ml) == 0) return true;
  }
  return false;
}

static bool built_member(const char *data, size_t len) { return built_member_of(data, len, true); }

static uint32_t be32(const unsigned char *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* The slices of a universal (fat) file: false when it is not one whose slices are archives */
static bool fat_archive_slices(const char *buf, size_t len, size_t *offs, size_t *sizes, size_t *count) {
  const unsigned char *u = (const unsigned char *)buf;
  if (len < 8) return false;
  uint32_t magic = be32(u);
  bool is64 = magic == 0xcafebabfu;
  if (magic != 0xcafebabeu && !is64) return false;
  uint32_t n = be32(u + 4);
  size_t entry = is64 ? 32 : 20;
  if (n == 0 || n > 16 || 8 + (size_t)n * entry > len) return false; /* (a Java class has this magic too) */
  for (uint32_t i = 0; i < n; i++) {
    const unsigned char *e = u + 8 + (size_t)i * entry;
    uint64_t off = is64 ? ((uint64_t)be32(e + 8) << 32 | be32(e + 12)) : be32(e + 8);
    uint64_t sz = is64 ? ((uint64_t)be32(e + 16) << 32 | be32(e + 20)) : be32(e + 12);
    if (off > len || sz > len - off || sz < 8 || memcmp(buf + off, "!<arch>\n", 8) != 0) return false;
    offs[i] = (size_t)off;
    sizes[i] = (size_t)sz;
  }
  *count = n;
  return true;
}

static bool is_archive_file(const char *abs_path) {
  int fd = open(abs_path, O_RDONLY);
  if (fd < 0) return false;
  unsigned char hdr[8] = {0};
  ssize_t n = read(fd, hdr, sizeof(hdr));
  close(fd);
  if (n == 8 && (memcmp(hdr, "!<arch>\n", 8) == 0 || memcmp(hdr, "!<thin>\n", 8) == 0)) return true;
  if (n == 8 && (be32(hdr) == 0xcafebabeu || be32(hdr) == 0xcafebabfu)) {
    size_t len = 0;
    char *buf = tmt_read_file(abs_path, &len);
    size_t offs[16], sizes[16], count = 0;
    bool fat = buf && fat_archive_slices(buf, len, offs, sizes, &count);
    free(buf);
    return fat;
  }
  return false;
}

/* The members of an archive (ar) in buf that this run did not build, into the digest */
static void digest_ar_members(const char *buf, size_t len, const char *label, tmt_strbuf *sb, bool *complete) {
  size_t off = 8, k = 0;
  while (len - off >= 60) {
    const char *hdr = buf + off;
    if (memcmp(hdr + 58, "`\n", 2) || tmt_runner_interrupted(NULL)) break;
    char size_txt[11];
    memcpy(size_txt, hdr + 48, 10);
    size_txt[10] = '\0';
    char *end = NULL;
    unsigned long long size = strtoull(size_txt, &end, 10);
    char first = size_txt[strspn(size_txt, " ")];
    if (end == size_txt || first < '0' || first > '9' ||
        end + strspn(end, " ") != size_txt + 10 || !tmt_ar_body_fits(len - off - 60, size)) break;
    const char *data = hdr + 60;
    size_t clen = (size_t)size;
    bool index = memcmp(hdr, "/ ", 2) == 0 || memcmp(hdr, "// ", 3) == 0 || memcmp(hdr, "/SYM64/", 7) == 0 ||
                 memcmp(hdr, "__.SYMDEF", 9) == 0;
    if (memcmp(hdr, "#1/", 3) == 0) {
      char field[14] = {0};
      memcpy(field, hdr + 3, 13);
      unsigned long nl = strtoul(field, &end, 10);
      if (field[0] < '0' || field[0] > '9' || end + strspn(end, " ") != field + 13 || !nl || nl > clen) break;
      index = nl >= 9 && memcmp(data, "__.SYMDEF", 9) == 0;
      data += nl;
      clen -= nl;
    }
    if (!index && !built_member(data, clen)) {
      char mhex[65];
      tmt_sha256_hex((const uint8_t *)data, clen, mhex);
      if (sb_appendf(sb, "A:%s#%zu=%s\n", label, k, mhex)) *complete = false;
      k++;
    }
    off += 60 + (size_t)size + ((size_t)size & 1u);
  }
  if (off != len) *complete = false;
}

static void append_thin_archive_members(const char *abs_path, tmt_strbuf *sb, bool *complete);

/* An archive's part of the digest: the members this run did not build (one it built adds nothing,
   so that its build id does not change the digest); false when abs_path is no archive */
static bool digest_archive(const char *abs_path, const char *label, tmt_strbuf *sb, bool *complete) {
  if (!is_archive_file(abs_path)) return false;
  size_t len = 0;
  char *buf = tmt_read_file(abs_path, &len);
  if (!buf) {
    *complete = false;
    return true;
  }
  size_t offs[16], sizes[16], count = 0;
  if (len >= 8 && memcmp(buf, "!<arch>\n", 8) == 0) {
    digest_ar_members(buf, len, label, sb, complete);
  } else if (len >= 8 && memcmp(buf, "!<thin>\n", 8) == 0) {
    append_thin_archive_members(abs_path, sb, complete);
  } else if (fat_archive_slices(buf, len, offs, sizes, &count)) {
    for (size_t i = 0; i < count; i++) {
      char sl[PATH_MAX + 16];
      snprintf(sl, sizeof(sl), "%s@%zu", label, i);
      digest_ar_members(buf + offs[i], sizes[i], sl, sb, complete);
    }
  } else *complete = false;
  free(buf);
  return true;
}

static uint32_t be32_loose(const unsigned char *p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static void note_loose_object(const char *abs_path) {
  size_t len = 0;
  char *buf = tmt_read_file(abs_path, &len);
  if (!buf) return;
  char sha[65];
  tmt_sha256_hex((const uint8_t *)buf, len, sha);
  sb_append(&g_digest_loose_shas, sha, 64);
  sb_append(&g_digest_loose_shas, "\n", 1);
  /* a universal object: an archiver (libtool -static) keeps each slice as its own member */
  const unsigned char *u = (const unsigned char *)buf;
  uint32_t magic = len >= 8 ? be32_loose(u) : 0;
  bool is64 = magic == 0xcafebabfu;
  if (magic == 0xcafebabeu || is64) {
    uint32_t n = be32_loose(u + 4);
    size_t entry = is64 ? 32 : 20;
    for (uint32_t i = 0; n <= 16 && 8 + (size_t)n * entry <= len && i < n; i++) {
      const unsigned char *e = u + 8 + (size_t)i * entry;
      uint64_t off = is64 ? ((uint64_t)be32_loose(e + 8) << 32 | be32_loose(e + 12)) : be32_loose(e + 8);
      uint64_t sz = is64 ? ((uint64_t)be32_loose(e + 16) << 32 | be32_loose(e + 20)) : be32_loose(e + 12);
      if (off > len || sz > len - off) break;
      tmt_sha256_hex(u + off, (size_t)sz, sha);
      sb_append(&g_digest_loose_shas, sha, 64);
      sb_append(&g_digest_loose_shas, "\n", 1);
    }
  }
  free(buf);
}

static bool is_build_artifact_file(const tmt_config *cfg, const char *abs_path) {
  int fd = open(abs_path, O_RDONLY);
  if (fd < 0) return false;
  unsigned char hdr[8] = {0};
  ssize_t n = read(fd, hdr, sizeof(hdr));
  close(fd);
  if (n < 4) return false;
  /* Static archives are read member by member (digest_archive): a member this run built, or one
     that is a loose object of the project, is left out; a prebuilt one is an input */
  (void)cfg;
  if (is_archive_file(abs_path)) return false;
  /* Objects and programs (ELF, Mach-O, LLVM bitcode of -flto) are what builds write, whichever run
     wrote them: a build stamp in one (__TIME__) or reusing it in an incremental build does not
     change the inputs. Their bytes are kept, so an archive member that is one of them is left out
     too */
  bool bitcode = (hdr[0] == 'B' && hdr[1] == 'C' && hdr[2] == 0xC0 && hdr[3] == 0xDE) ||
                 (hdr[0] == 0xDE && hdr[1] == 0xC0 && hdr[2] == 0x17 && hdr[3] == 0x0B);
  uint32_t m = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
               ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
  bool elf = hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F';
  bool macho = m == 0xfeedfaceu || m == 0xcefaedfeu || m == 0xfeedfacfu || m == 0xcffaedfeu ||
               m == 0xcafebabeu || m == 0xbebafecau || m == 0xcafebabfu || m == 0xbfbafecau; /* FAT64 too */
  if (!bitcode && !elf && !macho) return false;
  note_loose_object(abs_path);
  return true;
}

static bool path_matches_resolved_target(const char *abs_file, const char *target) {
  size_t tlen = strlen(target);
  if (strcmp(abs_file, target) == 0 || !strcmp(target, "/")) return true;
  if (tlen > 0 && strncmp(abs_file, target, tlen) == 0 && abs_file[tlen] == '/') return true;
  return false;
}

/* A build may replace an output link. Refresh both its own directory entry
   and its destination before fingerprinting and making any replay copies. */
static bool resolve_replay_outputs(tmt_config *cfg, const char *workdir, char resolved[][PATH_MAX]) {
  const char *outputs[] = {
    cfg->checkpoint_path, cfg->out_path, cfg->json_out, cfg->jsonl_out, cfg->sarif_out,
    cfg->markdown_out, cfg->html_out, cfg->write_baseline_path, cfg->emit_todos_path,
    cfg->outputs_log, workdir, cfg->sanitizer_baseline_log
  };
  _Static_assert(2 * sizeof(outputs) / sizeof(*outputs) == TMT_OUTPUT_MAX, "output path capacity");
  cfg->resolved_output_count = 0;
  for (size_t i = 0; i < sizeof(outputs) / sizeof(*outputs); i++) {
    const char *path = outputs[i];
    if (!path[0]) continue;
    struct stat st;
    bool exists = !lstat(path, &st);
    if (path == cfg->sanitizer_baseline_log && exists && !S_ISREG(st.st_mode)) continue;
    char *target = resolved[cfg->resolved_output_count];
    if (!realpath(path, target) && !resolve_output(path, target)) return false;
    cfg->resolved_outputs[cfg->resolved_output_count++] = target;
    if (exists && S_ISLNK(st.st_mode)) {
      char copy[PATH_MAX], parent[PATH_MAX];
      if (strlen(path) >= sizeof(copy)) return false;
      strcpy(copy, path);
      if (!realpath(dirname(copy), parent)) return false;
      const char *leaf = strrchr(path, '/');
      char *entry = resolved[cfg->resolved_output_count];
      int n = snprintf(entry, PATH_MAX, "%s/%s", !strcmp(parent, "/") ? "" : parent, leaf ? leaf + 1 : path);
      if (n < 0 || n >= PATH_MAX) return false;
      cfg->resolved_outputs[cfg->resolved_output_count++] = entry;
    }
  }
  return true;
}

bool path_matches_output_cfg(const tmt_config *cfg, const char *abs_file) {
  for (size_t i = 0; i < cfg->resolved_output_count; i++) {
    if (path_matches_resolved_target(abs_file, cfg->resolved_outputs[i])) return true;
  }
  return false;
}

typedef struct visited_dirs_s {
  char *failed;
  char (*dirs)[PATH_MAX];
  size_t count;
  size_t cap;
} visited_dirs;

static int vd_seen_or_add(visited_dirs *vd, const char *real_dir) {
  for (size_t i = 0; i < vd->count; i++) {
    if (strcmp(vd->dirs[i], real_dir) == 0) return true;
  }
  if (vd->count >= vd->cap) {
    size_t ncap = vd->cap ? vd->cap * 2 : 16;
    char (*p)[PATH_MAX] = (char (*)[PATH_MAX])realloc(vd->dirs, ncap * sizeof(*p));
    if (!p) return -1;
    vd->dirs = p;
    vd->cap = ncap;
  }
  snprintf(vd->dirs[vd->count++], PATH_MAX, "%s", real_dir);
  return false;
}

static int walk_checkpoint_inputs(const tmt_config *cfg, const char *cur_dir, const char *rel_prefix,
                                  int depth, visited_dirs *vd, target_file_list *out) {
  char real_cur[PATH_MAX];
  snprintf(vd->failed, PATH_MAX, "%s", cur_dir);
  if (!realpath(cur_dir, real_cur)) return -1;
  if (path_matches_output_cfg(cfg, real_cur)) return depth == 0 ? -1 : 0;
  int seen = vd_seen_or_add(vd, real_cur);
  if (seen) return seen < 0 ? -1 : 0;
  if (depth > 32 || (!depth && tfl_push_raw(out, real_cur, rel_prefix))) return -1;
  DIR *d = opendir(real_cur);
  if (!d) return -1;
  /* Only skip bookkeeping beside CMake's build markers. A source tree can have its own Testing directory. */
  struct stat marker;
  bool cache = !fstatat(dirfd(d), "CMakeCache.txt", &marker, AT_SYMLINK_NOFOLLOW) && S_ISREG(marker.st_mode);
  bool private_dir = !fstatat(dirfd(d), "CMakeFiles", &marker, AT_SYMLINK_NOFOLLOW) && S_ISDIR(marker.st_mode);
  bool script = private_dir && ((!fstatat(dirfd(d), "cmake_install.cmake", &marker, AT_SYMLINK_NOFOLLOW) && S_ISREG(marker.st_mode)) ||
                                (!fstatat(dirfd(d), "CTestTestfile.cmake", &marker, AT_SYMLINK_NOFOLLOW) && S_ISREG(marker.st_mode)));
  int rc = 0;
  while (!rc) {
    if (tmt_runner_interrupted(NULL)) { rc = -1; break; }
    errno = 0;
    struct dirent *de = readdir(d);
    if (!de) { if (errno) { snprintf(vd->failed, PATH_MAX, "%s", cur_dir); rc = -1; } break; }
    const char *name = de->d_name;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
    if (depth == 0 && (strcmp(name, ".git") == 0 || strcmp(name, ".worktree") == 0 ||
                       strcmp(name, ".tmt-c-work") == 0)) continue;
    if (has_suffix(name, ".dSYM")) continue;
    char full[PATH_MAX];
    int fn = snprintf(full, sizeof(full), "%s/%s", real_cur, name);
    snprintf(vd->failed, PATH_MAX, "%s", full);
    if (fn <= 0 || (size_t)fn >= sizeof(full)) { rc = -1; break; }
    if (path_matches_output_cfg(cfg, full)) continue;
    char rel[512];
    int rn = rel_prefix[0] ? snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, name)
                           : snprintf(rel, sizeof(rel), "%s", name);
    if (rn <= 0 || (size_t)rn >= sizeof(rel)) { rc = -1; break; }
    struct stat st;
    if (lstat(full, &st) != 0) { rc = -1; break; }
    bool internal = S_ISDIR(st.st_mode) && (!strcmp(name, "CMakeFiles") || !strcmp(name, "Testing"));
    bool control = S_ISREG(st.st_mode) && (!strcmp(name, "CMakeCache.txt") || !strcmp(name, "CTestTestfile.cmake") ||
                   !strcmp(name, "cmake_install.cmake") || !strcmp(name, "DartConfiguration.tcl") ||
                   !strcmp(name, ".ninja_deps") || !strcmp(name, ".ninja_log") || !strcmp(name, "install_manifest.txt"));
    if (tmt_cmake_metadata(cache, private_dir, script, internal, control)) continue;
    if (S_ISDIR(st.st_mode)) {
      rc = tfl_push_raw(out, full, rel);
      if (!rc) rc = walk_checkpoint_inputs(cfg, full, rel, depth + 1, vd, out);
    } else if (S_ISLNK(st.st_mode)) {
      rc = tfl_push_raw(out, full, rel);
      struct stat tst;
      if (rc == 0 && stat(full, &tst) == 0 && S_ISDIR(tst.st_mode)) {
        rc = walk_checkpoint_inputs(cfg, full, rel, depth + 1, vd, out);
      }
    } else if (S_ISREG(st.st_mode)) {
      if (is_build_artifact_file(cfg, full)) continue;
      rc = tfl_push_raw(out, full, rel);
    }
  }
  if (closedir(d) && !rc) {
    snprintf(vd->failed, PATH_MAX, "%s", cur_dir);
    return -1;
  }
  return rc;
}

/* A thin archive (ar T) holds only the names of its members: their contents are the input. The
   members of a prebuilt one are added to the digest (one this run built is not hashed at all) */
static void append_thin_archive_members(const char *abs_path, tmt_strbuf *sb, bool *complete) {
  size_t len = 0;
  char *ar = tmt_read_file(abs_path, &len);
  if (!ar || len < 8 || memcmp(ar, "!<thin>\n", 8) != 0) {
    *complete = false;
    free(ar);
    return;
  }
  /* the names are relative to the directory of the archive's path as the linker opens it (GNU ld
     does not follow a link to it first) */
  char dir[PATH_MAX];
  snprintf(dir, sizeof(dir), "%s", abs_path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = '\0';
  const char *names = NULL;
  size_t names_len = 0;
  size_t off = 8;
  while (len - off >= 60) {
    const char *hdr = ar + off;
    if (memcmp(hdr + 58, "`\n", 2) || tmt_runner_interrupted(NULL)) break;
    char size_txt[11];
    memcpy(size_txt, hdr + 48, 10);
    size_txt[10] = '\0';
    char *end = NULL;
    unsigned long long size = strtoull(size_txt, &end, 10);
    char first = size_txt[strspn(size_txt, " ")];
    if (end == size_txt || first < '0' || first > '9' ||
        end + strspn(end, " ") != size_txt + 10) break;
    char name[PATH_MAX] = "";
    bool inline_data = false;
    if (memcmp(hdr, "// ", 3) == 0) {
      inline_data = true;
      if (size <= len - off - 60) {
        names = hdr + 60;
        names_len = (size_t)size;
      }
    } else if (memcmp(hdr, "/ ", 2) == 0 || memcmp(hdr, "/SYM64/", 7) == 0) {
      inline_data = true;
    } else if (hdr[0] == '/' && hdr[1] >= '0' && hdr[1] <= '9') {
      char field[16] = {0};
      memcpy(field, hdr + 1, 15);
      unsigned long at = strtoul(field, &end, 10);
      if (end + strspn(end, " ") != field + 15 || !names || at >= names_len ||
          (at && names[at - 1] != '\n')) break;
      const char *stop = memchr(names + at, '\n', names_len - at);
      if (!stop) break;
      size_t nl = (size_t)(stop - (names + at));
      if (nl && names[at + nl - 1] == '/') nl--;
      if (!nl || nl >= sizeof(name) || memchr(names + at, 0, nl)) break;
      memcpy(name, names + at, nl);
      name[nl] = '\0';
    } else {
      size_t nl = 0;
      while (nl < 16 && hdr[nl] != '/' && hdr[nl] != ' ') nl++;
      if (!nl || memchr(hdr, 0, nl)) break;
      memcpy(name, hdr, nl);
      name[nl] = '\0';
    }
    if (name[0]) {
      char member[PATH_MAX];
      char mhex[65] = "unreadable";
      int mn = name[0] == '/' ? snprintf(member, sizeof(member), "%s", name)
                              : snprintf(member, sizeof(member), "%s/%s", dir, name);
      size_t mlen = 0;
      char *mdata = mn > 0 && (size_t)mn < sizeof(member) ? tmt_read_file(member, &mlen) : NULL;
      if (mdata) tmt_sha256_hex((const uint8_t *)mdata, mlen, mhex);
      if (!mdata || (!built_member_of(mdata, mlen, false) && sb_appendf(sb, "T:%s=%s\n", name, mhex))) *complete = false;
      free(mdata);
    }
    if (!inline_data) {
      off += 60; /* a thin archive keeps no member data */
    } else {
      if (!tmt_ar_body_fits(len - off - 60, size)) break;
      off += 60 + (size_t)size + ((size_t)size & 1u);
    }
  }
  if (off != len) *complete = false;
  free(ar);
}

static void append_build_env_fingerprint(tmt_strbuf *sb) {
  static const char *const k_env_vars[] = {
    "CFLAGS", "CPPFLAGS", "CXXFLAGS", "LDFLAGS", "LDLIBS", "LIBS",
    "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH",
    "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "PKG_CONFIG_PATH",
    "CC", "CXX", "TMT_REAL_CC", "TMT_REAL_CXX",
    "SDKROOT", "DEVELOPER_DIR", "MACOSX_DEPLOYMENT_TARGET",
    "TMT_LIBCLANG", "ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS",
    "LC_ALL", "LANG"
  };
  for (size_t i = 0; i < sizeof(k_env_vars) / sizeof(k_env_vars[0]); i++) {
    const char *v = getenv(k_env_vars[i]);
    if (!v) sb_appendf(sb, "|E:%s=U", k_env_vars[i]);
    else sb_appendf(sb, "|E:%s=S%zu:%s", k_env_vars[i], strlen(v), v);
  }
}

/* Variables of the session, the terminal, the editor or the CI job: they change from run to run, and are
   taken to say nothing of what a test does (README names them). A name ending in '*' stands for every one that starts so */
static bool volatile_env(const char *entry) {
  static const char *const k_names[] = {
    "PWD", "OLDPWD", "SHLVL", "_", "TMPDIR", "MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKE_TERMOUT", "MAKE_TERMERR",
    "TERM", "COLORTERM", "TERM_*", "COLUMNS", "LINES", "WINDOWID", "LC_TERMINAL*", "TMUX*", "STY",
    "ALACRITTY_*", "GHOSTTY_*", "ITERM_*", "KITTY_*", "KONSOLE_*", "VSCODE_*", "VTE_VERSION", "WEZTERM_*", "ZELLIJ*",
    "SSH_*", "XPC_*", "SECURITYSESSIONID", "Apple_PubSub_Socket_Render", "__CF*", "MallocNanoZone",
    "DBUS_SESSION_BUS_ADDRESS", "DISPLAY", "WAYLAND_DISPLAY", "XDG_*", "INVOCATION_ID", "JOURNAL_STREAM",
    "CI", "GITHUB_*", "RUNNER_*", "TMT_PROGRESS_INTERVAL_SEC"
  };
  size_t len = strcspn(entry, "=");
  for (size_t i = 0; i < sizeof(k_names) / sizeof(k_names[0]); i++) {
    size_t n = strlen(k_names[i]);
    if (k_names[i][n - 1] == '*' ? len >= n - 1 && memcmp(entry, k_names[i], n - 1) == 0
                                 : len == n && memcmp(entry, k_names[i], n) == 0) return true;
  }
  return false;
}

static int cmp_cstr_ptr(const void *a, const void *b);
extern char **environ;

/* Every variable a test may read decides its verdicts */
static bool append_test_env_fingerprint(tmt_strbuf *sb) {
  size_t n = 0, kept = 0;
  while (environ && environ[n]) n++;
  const char **vars = (const char **)malloc((n + 1) * sizeof(*vars));
  if (!vars) return false;
  for (size_t i = 0; i < n; i++) {
    if (!volatile_env(environ[i])) vars[kept++] = environ[i];
  }
  qsort(vars, kept, sizeof(*vars), cmp_cstr_ptr);
  bool ok = true;
  for (size_t i = 0; i < kept && ok; i++) ok = sb_appendf(sb, "|V%zu:", strlen(vars[i])) == 0 && sb_append_str(sb, vars[i]) == 0;
  free(vars);
  return ok;
}

typedef struct {
  char **items;
  size_t count;
  size_t cap;
  const char *abs_proj;
  size_t proj_len;
  const char *base_dir;
  bool incomplete;
  char *failed;
} ext_inc_list;

static int cmp_cstr_ptr(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Directory iteration order must not affect reuse. Each entry contains its root and
   a relative name, which can itself contain a newline or a field delimiter. */
static bool append_clone_inputs(const tmt_config *cfg, const char *project, const char *workdir, tmt_strbuf *fp, char *failed) {
  if (!cfg->clone_include_count) return true;
  tmt_strbuf entries = {0};
  char err[256] = {0};
  bool ok = !tmt_source_replay_validate_includes(cfg, project, workdir, &entries, err, sizeof(err));
  if (ok && entries.len) {
    size_t count = 0;
    for (size_t i = 0; i < entries.len; i += strlen(entries.data + i) + 1) count++;
    const char **records = calloc(count, sizeof(*records));
    if (!records) ok = false;
    if (ok) {
      size_t k = 0;
      for (size_t i = 0; i < entries.len; i += strlen(entries.data + i) + 1) records[k++] = entries.data + i;
      qsort(records, count, sizeof(*records), cmp_cstr_ptr);
      for (size_t j = 0; ok && j < count; j++) {
        ok = !sb_appendf(fp, "|CI%zu:%s", strlen(records[j]), records[j]);
      }
    }
    free(records);
  }
  sb_free(&entries);
  if (!ok) snprintf(failed, PATH_MAX, "%s", err[0] ? err : "out of memory");
  return ok;
}

static void collect_ext_include_cb(const char *path, void *data) {
  ext_inc_list *l = (ext_inc_list *)data;
  if (!path || !path[0] || l->incomplete) return;
  snprintf(l->failed, PATH_MAX, "%s", path);
  char rel[PATH_MAX], resolved[PATH_MAX];
  const char *p = path;
  if (p[0] != '/') {
    int n = snprintf(rel, sizeof(rel), "%s/%s", l->base_dir, p);
    if (n < 0 || (size_t)n >= sizeof(rel)) { l->incomplete = true; return; }
    p = rel;
  }
  if (!realpath(p, resolved)) { l->incomplete = true; return; }
  /* Only headers outside the project root need separate hashing; in-project files are already in proj_digest. */
  if (strncmp(resolved, l->abs_proj, l->proj_len) == 0 &&
      (resolved[l->proj_len] == '/' || resolved[l->proj_len] == '\0')) {
    return;
  }
  if (l->count >= l->cap) {
    size_t ncap = l->cap ? l->cap * 2 : 32;
    char **np = (char **)realloc(l->items, ncap * sizeof(*np));
    if (!np) { l->incomplete = true; return; }
    l->items = np;
    l->cap = ncap;
  }
  char *dup = strdup(resolved);
  if (!dup) { l->incomplete = true; return; }
  l->items[l->count++] = dup;
}

static void write_baseline_tus_file(const char *workdir, uint64_t build_id, const char *abs_proj,
                                    const char *compile_key) {
  size_t ctx_count = 0;
  tmt_header_context *contexts = tmt_header_contexts_load(workdir, build_id, &ctx_count, NULL);
  if (compile_key && compile_key[0]) {
    contexts = tmt_compile_records_merge(abs_proj, compile_key, contexts, &ctx_count, NULL);
  }
  if (contexts && ctx_count > 0) {
    tmt_strbuf sb;
    sb_init(&sb);
    for (size_t i = 0; i < ctx_count; i++) {
      if (contexts[i].source[0]) sb_appendf(&sb, "%s\n", contexts[i].source);
    }
    char tus_path[1280];
    snprintf(tus_path, sizeof(tus_path), "%s/baseline-tus.txt", workdir);
    (void)tmt_write_file_atomic(tus_path, sb.data ? sb.data : "", sb.len);
    sb_free(&sb);
  }
  tmt_header_contexts_free(contexts, ctx_count);
}

static int cmp_ctx_by_source(const void *a, const void *b) {
  const tmt_header_context *x = *(const tmt_header_context *const *)a;
  const tmt_header_context *y = *(const tmt_header_context *const *)b;
  int c = strcmp(x->source, y->source);
  if (c != 0) return c;
  int min_argc = x->argc < y->argc ? x->argc : y->argc;
  for (int i = 0; i < min_argc; i++) {
    c = strcmp(x->args[i], y->args[i]);
    if (c != 0) return c;
  }
  return (x->argc > y->argc) - (x->argc < y->argc);
}

static bool append_external_includes_fingerprint(const char *workdir, uint64_t build_id,
                                                 const char *abs_proj, const tmt_mutant_list *mutants,
                                                 bool is_source_only, const char *compile_key,
                                                 char *failed, tmt_strbuf *sb) {
  bool complete = true;
  failed[0] = 0;
  size_t ctx_count = 0;
  tmt_header_context *contexts = tmt_header_contexts_load(workdir, build_id, &ctx_count, failed);
  if (!failed[0] && compile_key && compile_key[0]) {
    contexts = tmt_compile_records_merge(abs_proj, compile_key, contexts, &ctx_count, failed);
  }
  complete = !failed[0];
  if (!complete || !ctx_count) {
    tmt_header_contexts_free(contexts, ctx_count);
    return complete;
  }

  /* With compile records merged across incremental builds, all build TUs (a test's too, whose header
     outside the project decides what it checks) remain stable and are hashed. Without them,
     non-target TUs may be skipped by an incremental build on resume: only target-relevant ones */
  bool every_unit = is_source_only || (compile_key && compile_key[0]);
  char **target_reals = NULL;
  size_t nt = 0, cap_t = 0;
  if (!every_unit) {
    for (size_t i = 0; i < mutants->count; i++) {
      char joined[PATH_MAX], resolved[PATH_MAX];
      int n = snprintf(joined, sizeof(joined), "%s/%s", abs_proj, mutants->items[i].file);
      if (n <= 0 || (size_t)n >= sizeof(joined)) continue;
      if (!realpath(joined, resolved)) continue;
      bool dup = false;
      for (size_t k = 0; k < nt; k++) {
        if (strcmp(target_reals[k], resolved) == 0) { dup = true; break; }
      }
      if (!dup) {
        if (nt >= cap_t) {
          size_t ncap = cap_t ? cap_t * 2 : 16;
          char **np = (char **)realloc(target_reals, ncap * sizeof(*np));
          if (!np) { complete = false; break; }
          target_reals = np;
          cap_t = ncap;
        }
        char *s = strdup(resolved);
        if (!s) { complete = false; break; }
        target_reals[nt++] = s;
      }
    }
  }

  const tmt_header_context **selected = (const tmt_header_context **)malloc(ctx_count * sizeof(*selected));
  if (!selected) complete = false;
  size_t nsel = 0;
  for (size_t ci = 0; selected && ci < ctx_count; ci++) {
    tmt_header_context *ctx = &contexts[ci];
    if (cmake_configure_probe(ctx)) continue;
    /* A source the build made, compiled and removed (a configure probe) is no input of its own */
    if (access(ctx->source, F_OK) != 0) {
      if (errno != ENOENT && errno != ENOTDIR) complete = false;
      continue;
    }
    bool relevant = every_unit;
    if (!relevant) {
      for (size_t k = 0; k < nt && !relevant; k++) {
        if (strcmp(ctx->source, target_reals[k]) == 0) relevant = true;
      }
      for (size_t k = 0; k < nt && !relevant; k++) {
        if (tmt_header_context_find(ctx, 1, target_reals[k]) != NULL) relevant = true;
      }
    }
    if (relevant) selected[nsel++] = ctx;
  }
  if (nsel > 1) qsort(selected, nsel, sizeof(*selected), cmp_ctx_by_source);

  ext_inc_list ext = { .abs_proj = abs_proj, .proj_len = strlen(abs_proj), .failed = failed };
  for (size_t si = 0; !ext.incomplete && si < nsel; si++) {
    const tmt_header_context *ctx = selected[si];
    if (si > 0 && cmp_ctx_by_source(&selected[si - 1], &selected[si]) == 0) continue;
    if (sb_appendf(sb, "|TU:%zu:%s", strlen(ctx->source), ctx->source)) complete = false;
    for (int a = 0; a < ctx->argc; a++) {
      if (sb_appendf(sb, "|A%zu:%s", strlen(ctx->args[a]), ctx->args[a])) complete = false;
    }
    ext.base_dir = ctx->directory;
    tmt_scan_opts sopts = { .visit_include = collect_ext_include_cb, .include_data = &ext };
    tmt_site_list dummy;
    if (tmt_ast_scan_file(ctx->input_path, ctx->source, ctx->args, ctx->argc, &sopts, &dummy) != 0) {
      if (!ext.incomplete) snprintf(failed, PATH_MAX, "%s", ctx->input_path);
      ext.incomplete = true;
    }
    tmt_site_list_free(&dummy);
  }
  free(selected);

  if (ext.count > 1) qsort(ext.items, ext.count, sizeof(ext.items[0]), cmp_cstr_ptr);
  for (size_t i = 0; !ext.incomplete && i < ext.count; i++) {
    if (i > 0 && strcmp(ext.items[i], ext.items[i - 1]) == 0) continue;
    char fhex[65];
    if (tmt_sha256_file_hex(ext.items[i], fhex, tmt_runner_interrupted) == 0) {
      if (sb_appendf(sb, "|XH%zu:%s=%s", strlen(ext.items[i]), ext.items[i], fhex)) complete = false;
    } else {
      snprintf(failed, PATH_MAX, "%s", ext.items[i]);
      ext.incomplete = true;
    }
  }
  if (ext.incomplete) complete = false;
  if (complete) failed[0] = 0;
  for (size_t i = 0; i < ext.count; i++) free(ext.items[i]);
  free(ext.items);
  for (size_t k = 0; k < nt; k++) free(target_reals[k]);
  free(target_reals);
  tmt_header_contexts_free(contexts, ctx_count);
  return complete;
}

static bool workdir_has_build_sidecar_sites(const char *workdir, uint64_t build_id) {
  char objs_dir[PATH_MAX];
  snprintf(objs_dir, sizeof(objs_dir), "%s/objs", workdir);
  DIR *dir = opendir(objs_dir);
  if (!dir) return false;
  char expected_build[32];
  snprintf(expected_build, sizeof(expected_build), "BUILD\t%016" PRIx64 "\n", build_id);
  bool found = false;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL && !found) {
    size_t nl = strlen(de->d_name);
    if (nl < 4 || strcmp(de->d_name + nl - 4, ".tsv") != 0) continue;
    char p[PATH_MAX];
    int pn = snprintf(p, sizeof(p), "%s/%s", objs_dir, de->d_name);
    if (pn <= 0 || (size_t)pn >= sizeof(p)) continue;
    size_t sl = 0;
    char *data = tmt_read_file(p, &sl);
    if (data && strstr(data, expected_build) != NULL && (strstr(data, "\nSITE2\t") != NULL || strstr(data, "\nSITE\t") != NULL)) {
      found = true;
    }
    free(data);
  }
  closedir(dir);
  return found;
}

static bool compute_project_content_digest(const tmt_config *cfg, const char *abs_proj,
                                           const char *workdir, uint64_t build_id, char out_hex[65], char *failed) {
  target_file_list files = {0};
  visited_dirs vd = {.failed = failed};
  free(g_digest_built_shas);
  g_digest_built_shas = load_built_object_shas(workdir, build_id);
  sb_free(&g_digest_loose_shas);
  sb_init(&g_digest_loose_shas);
  bool complete = walk_checkpoint_inputs(cfg, abs_proj, "", 0, &vd, &files) == 0;
  free(vd.dirs);
  if (files.count > 1) {
    qsort(files.items, files.count, sizeof(target_file), cmp_target_file);
  }
  /* This run's log of outputs, reached through a link to where TMPDIR is (its name is new each run) */
  struct stat log_st;
  bool have_log = cfg->outputs_log[0] && stat(cfg->outputs_log, &log_st) == 0;
  /* The objects reached through links are noted before any archive is read (the order of names
     must not decide whether an archive member is one of them) */
  for (size_t i = 0; complete && i < files.count; i++) {
    struct stat lst, tst;
    char real_target[PATH_MAX];
    if (lstat(files.items[i].abs_path, &lst) == 0 && S_ISLNK(lst.st_mode) && stat(files.items[i].abs_path, &tst) == 0 &&
        S_ISREG(tst.st_mode) && realpath(files.items[i].abs_path, real_target)) {
      (void)is_build_artifact_file(cfg, real_target);
    }
  }
  tmt_strbuf sb;
  sb_init(&sb);
  for (size_t i = 0; complete && i < files.count; i++) {
    if (tmt_runner_interrupted(NULL)) { complete = false; break; }
    snprintf(failed, PATH_MAX, "%s", files.items[i].abs_path);
    struct stat lst, fst;
    if (lstat(files.items[i].abs_path, &lst)) { complete = false; break; }
    bool exists = stat(files.items[i].abs_path, &fst) == 0;
    if (!exists && (!S_ISLNK(lst.st_mode) || (errno != ENOENT && errno != ENOTDIR && errno != ELOOP))) {
      complete = false;
      break;
    }
    if (have_log && exists && fst.st_dev == log_st.st_dev &&
        fst.st_ino == log_st.st_ino) {
      continue;
    }
    if (S_ISDIR(lst.st_mode)) {
      if (sb_appendf(&sb, "D:%zu:%s=%o\n", strlen(files.items[i].rel_path), files.items[i].rel_path,
                     (unsigned)(lst.st_mode & 07777))) complete = false;
      continue;
    }
    char real_target[PATH_MAX];
    bool output = false;
    if (S_ISLNK(lst.st_mode) && exists) {
      if (!realpath(files.items[i].abs_path, real_target)) { complete = false; break; }
      output = path_matches_output_cfg(cfg, real_target);
    }
    if (exists && !output && (S_ISREG(fst.st_mode) || S_ISDIR(fst.st_mode))) {
      if (sb_appendf(&sb, "X:%s=%o\n", files.items[i].rel_path, (unsigned)(fst.st_mode & 07777))) complete = false;
    }
    if (S_ISLNK(lst.st_mode)) {
      char link_target[PATH_MAX];
      ssize_t ln = readlink(files.items[i].abs_path, link_target, sizeof(link_target));
      if (ln < 0 || (size_t)ln >= sizeof(link_target)) { complete = false; break; }
      link_target[ln] = '\0';
      char fhex[65] = "dangling";
      if (exists && !output) {
        if (S_ISREG(fst.st_mode) && is_build_artifact_file(cfg, real_target)) {
          snprintf(fhex, sizeof(fhex), "built"); /* a link to this run's output: its name is what counts */
        } else if (S_ISREG(fst.st_mode) && digest_archive(files.items[i].abs_path, files.items[i].rel_path, &sb, &complete)) {
          snprintf(fhex, sizeof(fhex), "archive"); /* its members are above */
        } else if (S_ISREG(fst.st_mode)) {
          if (tmt_sha256_file_hex(files.items[i].abs_path, fhex, tmt_runner_interrupted) != 0) {
            complete = false;
            break;
          }
        } else if (S_ISDIR(fst.st_mode)) {
          snprintf(fhex, sizeof(fhex), "dir");
        } else {
          snprintf(fhex, sizeof(fhex), "other");
        }
      }
      if (sb_appendf(&sb, "L:%s->%s=%s\n", files.items[i].rel_path, link_target, fhex)) complete = false;
    } else {
      char fhex[65];
      if (digest_archive(files.items[i].abs_path, files.items[i].rel_path, &sb, &complete)) {
        /* its members, without the ones this run built */
      } else if (tmt_sha256_file_hex(files.items[i].abs_path, fhex, tmt_runner_interrupted) == 0) {
        if (sb_appendf(&sb, "F:%s=%s\n", files.items[i].rel_path, fhex)) complete = false;
      } else complete = false;
    }
  }
  tmt_sha256_hex((const uint8_t *)(sb.data ? sb.data : ""), sb.len, out_hex);
  sb_free(&sb);
  tfl_free(&files);
  free(g_digest_built_shas);
  g_digest_built_shas = NULL;
  sb_free(&g_digest_loose_shas);
  if (complete) failed[0] = 0;
  return complete;
}

enum { REPLAY_WINDOW = 8 };
typedef struct {
  double elapsed, build, test;
} replay_sample;

typedef struct active_probe_s {
  const char *id;
  double start, limit;
  struct active_probe_s *next;
} active_probe;

typedef struct worker_pool_s {
  active_probe *active;
  const tmt_config *cfg;
  const char *abs_proj;
  const char *workdir;
  const char *ckpt_fp;
  uint64_t manifest_bid;
  double mutant_timeout;
  const trace_summary *base_ts;
  const int *equiv_rep;
  const test_file_cov *test_files;
  size_t test_file_count;
  const char *formatted_test_file_cmd;
  tmt_mutant_list *mutants;
  tmt_stats *stats;
  pthread_mutex_t mu;
  pthread_cond_t progress_cond;
  bool progress_cond_monotonic;
  bool progress_stop;
  const char *progress_label;
  size_t next_idx;
  double progress_start_sec;
  double progress_last_sec;
  double progress_interval_sec;
  size_t progress_total;
  size_t source_total, source_done;
  tmt_compile_list seen_compiles;
  bool prebuild_noted;
  int jobs;
  replay_sample recent[REPLAY_WINDOW];
  size_t progress_completed;
  size_t progress_killed;
  size_t progress_survived;
  size_t progress_unreached;
  size_t progress_other;
  size_t progress_last_emitted_completed;
  uint64_t progress_emitted;
  bool progress_is_tty;
  /* What killed each mutant whose kill nothing confirmed yet: 0 nothing (or confirmed), 1 --test-cmd, 2 + i
     test file i, with the flags below (NULL: out of memory, no kill is checked) */
  uint32_t *killers;
} worker_pool;

#define KILLED_IN_COPY 0x80000000u /* in a build copy */
#define KILLED_IN_POOL 0x40000000u /* beside other trials, which may have caused it */
#define KILL_FLAGS (KILLED_IN_COPY | KILLED_IN_POOL)

/* Record a verdict in the checkpoint. A kill that is still to be confirmed stays out of it: a run
   interrupted before that would hand it to the resumed run, which takes every saved verdict as final */
static void save_verdict(const worker_pool *wp, size_t i) {
  const tmt_mutant *m = &wp->mutants->items[i];
  if (m->verdict == TMT_V_KILLED && (!wp->killers || wp->killers[i])) return;
  record_checkpoint(wp->cfg->checkpoint_path, wp->ckpt_fp, m);
}

static void confirm_kill(worker_pool *wp, size_t i) {
  wp->killers[i] = 0;
  save_verdict(wp, i);
}

/* Entries live on worker stacks and are visible only under mu, newest first. */
static int run_probe(worker_pool *wp, const tmt_mutant *m, bool control, const char *cmd, const char *const *env,
                     double limit, tmt_proc_result *result) {
  pthread_mutex_lock(&wp->mu);
  active_probe current = {m->id, tmt_now_sec(), limit, wp->active};
  wp->active = &current;
  pthread_mutex_unlock(&wp->mu);

  int rc = tmt_runner_exec(control ? NULL : m, cmd, wp->abs_proj, env, limit, wp->cfg->kill_grace_sec,
                           wp->cfg->network_none, result);

  pthread_mutex_lock(&wp->mu);
  active_probe **link = &wp->active;
  while (*link != &current) link = &(*link)->next;
  *link = current.next;
  pthread_mutex_unlock(&wp->mu);
  return rc;
}

static void wp_record_progress_locked(worker_pool *wp, uint32_t verdict) {
  wp->progress_completed++;
  if (verdict == TMT_V_KILLED) {
    wp->progress_killed++;
  } else if (verdict == TMT_V_INPUT_GAP || verdict == TMT_V_ASSERTION_GAP ||
             verdict == TMT_V_SOURCE_SURVIVOR || verdict == TMT_V_PROBED_SURVIVOR ||
             verdict == TMT_V_UNTESTED_CHANGE || verdict == TMT_V_WEAKENED_TEST) {
    wp->progress_survived++;
  } else if (verdict == TMT_V_UNREACHED) {
    wp->progress_unreached++;
  } else {
    wp->progress_other++;
  }
}

/* Called under the worker lock, once per completed build copy. */
static void note_repeated_compiles(worker_pool *wp, const tmt_compile_list *list, const char *target) {
  for (size_t i = 0; i < list->count && !wp->prebuild_noted; i++) {
    for (size_t j = 0; j < wp->seen_compiles.count; j++) {
      if (wp->seen_compiles.hashes[j] != list->hashes[i]) continue;
      if (is_header_ext(target)) {
        char clean[512];
        tmt_sanitize_terminal(target, clean, sizeof(clean));
        fprintf(stderr, "[tmtc] source replays appear to recompile the same non-mutated source. "
                        "Mutating header %s may require rebuilding dependent translation unit %s.\n",
                clean, list->sources[i]);
      } else fprintf(stderr, "[tmtc] source replays appear to recompile the same non-mutated source. "
                      "For incremental builds, prebuild the ordinary target once in a private checkout "
                      "with matching compiler and flags before analysis. Keep its objects separate from instrumented outputs.\n");
      wp->prebuild_noted = true;
      return;
    }
    if (wp->seen_compiles.count < 32) wp->seen_compiles.hashes[wp->seen_compiles.count++] = list->hashes[i];
  }
}

static void wp_record_replay_locked(worker_pool *wp, double elapsed, double build, double test) {
  wp->recent[wp->source_done % REPLAY_WINDOW] = (replay_sample){elapsed, build, test};
  wp->source_done++;
}

/* Source work only. The baseline might have nothing to build, and probes do not rebuild. */
static void wp_replay_estimate_locked(const worker_pool *wp, char *out, size_t cap) {
  size_t count = wp->source_done < REPLAY_WINDOW ? wp->source_done : REPLAY_WINDOW;
  if (!count) return;
  replay_sample sum = {0};
  for (size_t i = 0; i < count; i++) {
    sum.elapsed += wp->recent[i].elapsed;
    sum.build += wp->recent[i].build;
    sum.test += wp->recent[i].test;
  }
  char eta[96] = "";
  if (wp->source_done < wp->source_total && wp->jobs > 0) {
    size_t remaining = wp->source_total - wp->source_done;
    size_t batches = 1 + (remaining - 1) / (size_t)wp->jobs;
    char duration[64];
    format_duration_eta(sum.elapsed / count * batches, duration, sizeof(duration));
    snprintf(eta, sizeof(eta), " source ETA ~%s", duration);
  }
  snprintf(out, cap, "%s (last %zu source replays: mean=%.2fs build=%.2fs test=%.2fs)",
           eta, count, sum.elapsed / count, sum.build / count, sum.test / count);
}

static void wp_format_progress_line_locked(worker_pool *wp, double now,
                                           char *out_line, size_t out_cap) {
  double elapsed = now - wp->progress_start_sec;
  if (elapsed < 0.0) elapsed = 0.0;
  char elapsed_buf[64];
  format_duration_eta(elapsed, elapsed_buf, sizeof(elapsed_buf));
  double pct = (wp->progress_total > 0)
               ? (100.0 * (double)wp->progress_completed / (double)wp->progress_total)
               : 100.0;
  if (pct > 100.0) pct = 100.0;
  const char *label = (wp->progress_label && wp->progress_label[0]) ? wp->progress_label : "progress";
  char estimate[256] = "";
  wp_replay_estimate_locked(wp, estimate, sizeof(estimate));
  char active[128] = "";
  const active_probe *oldest = wp->active;
  if (oldest) {
    while (oldest->next) oldest = oldest->next;
    snprintf(active, sizeof(active), " active=%s %.2fs/%.3fs", oldest->id,
             now - oldest->start, oldest->limit);
  }
  snprintf(out_line, out_cap,
           "[tmtc] %s: %zu/%zu (%.1f%%) killed=%zu survived=%zu unreached=%zu other=%zu elapsed=%s%s%s\n",
           label, wp->progress_completed, wp->progress_total, pct,
           wp->progress_killed, wp->progress_survived,
           wp->progress_unreached, wp->progress_other, elapsed_buf, estimate, active);
  wp->progress_last_sec = now;
  wp->progress_last_emitted_completed = wp->progress_completed;
  wp->progress_emitted++;
}

static void wp_init_progress_cond(pthread_cond_t *cond, bool *out_monotonic) {
  *out_monotonic = false;
#if defined(_POSIX_CLOCK_SELECTION) && !defined(__APPLE__)
  pthread_condattr_t attr;
  if (pthread_condattr_init(&attr) == 0) {
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
        pthread_cond_init(cond, &attr) == 0) {
      *out_monotonic = true;
      pthread_condattr_destroy(&attr);
      return;
    }
    pthread_condattr_destroy(&attr);
  }
#endif
  pthread_cond_init(cond, NULL);
}

static void *progress_monitor_fn(void *arg) {
  worker_pool *wp = (worker_pool *)arg;
  for (;;) {
    char line[768];
    bool emit = false;
    bool done = false;

    pthread_mutex_lock(&wp->mu);
    if (!wp->progress_stop) {
      double now = tmt_now_sec();
      double remain = wp->progress_interval_sec - (now - wp->progress_last_sec);
      if (remain > 0.0) {
        progress_wait(&wp->progress_cond, &wp->mu, wp->progress_cond_monotonic, remain);
      }
    }
    double now = tmt_now_sec();
    double since_last = now - wp->progress_last_sec;
    if (wp->progress_stop) {
      done = true;
      if (!wp->stats->interrupted && wp->progress_completed > 0 &&
          wp->progress_last_emitted_completed < wp->progress_completed &&
          tmt_progress_should_emit(wp->cfg->quiet, wp->progress_is_tty,
                                   wp->progress_completed, wp->progress_total,
                                   since_last, wp->progress_interval_sec,
                                   wp->progress_emitted)) {
        wp_format_progress_line_locked(wp, now, line, sizeof(line));
        emit = true;
      }
    } else if (tmt_progress_should_emit(wp->cfg->quiet, wp->progress_is_tty,
                                        wp->progress_completed, wp->progress_total,
                                        since_last, wp->progress_interval_sec,
                                        wp->progress_emitted)) {
      wp_format_progress_line_locked(wp, now, line, sizeof(line));
      emit = true;
    }
    pthread_mutex_unlock(&wp->mu);

    /* Single dedicated writer thread guarantees strictly monotonic stderr progress ordering */
    if (emit) {
      fputs(line, stderr);
      fflush(stderr);
    }
    if (done) break;
  }
  return NULL;
}

/* An unmutated run of a test command passed, alone in the tree: what it killed before that was not killed
   by something an earlier trial left behind. That says nothing of the kills of a pool of workers
   (KILLED_IN_POOL): the trials that may have caused those are over */
static void trust_kills(worker_pool *wp, uint32_t killer) {
  for (size_t i = 0; wp->killers && wp->jobs == 1 && i < wp->mutants->count; i++) {
    if (wp->killers[i] == killer) confirm_kill(wp, i);
  }
}

static uint32_t pool_flag(const worker_pool *wp) {
  return wp->jobs > 1 ? KILLED_IN_POOL : 0;
}

/* Isolated source replay (--source-only, pr-revert, or a mutant no probe can stand for) */
static bool judged_in_copy(const worker_pool *wp, const tmt_mutant *m) {
  return !m->probe_eligible || wp->cfg->source_only || wp->cfg->profile == TMT_PROFILE_SOURCE_ONLY ||
         m->rule == TMT_RULE_PR_REVERT;
}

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
    if (wp->equiv_rep && wp->equiv_rep[i] >= 0) continue;

    if (judged_in_copy(wp, m)) {
      double t0 = tmt_now_sec();
      uint32_t sv = TMT_V_ERROR;
      char sev[32] = {0}, sdet[256] = {0};
      double build_sec = 0, test_sec = 0;
      tmt_compile_list compiles = {0};
      tmt_mutant formed;
      const tmt_mutant *rebuilt = m;
      if (m->rule == TMT_RULE_CMP_MARGIN) {
        formed = *m;
        if (tmt_margin_source_form(m, formed.replacement, sizeof(formed.replacement)) != 0 ||
            source_span_has_break(wp->abs_proj, m)) {
          sv = TMT_V_NON_VIABLE;
          snprintf(sev, sizeof(sev), "static");
          snprintf(sdet, sizeof(sdet), "no safe single-line comparison margin rewrite");
          rebuilt = NULL;
        } else {
          rebuilt = &formed;
        }
      }
      if (rebuilt) {
        tmt_source_replay_mutant(wp->cfg, wp->abs_proj, wp->workdir, i, wp->mutant_timeout, rebuilt, &sv, sev, sdet,
                                 &test_sec, &build_sec, wp->cfg->quiet || wp->source_total < 2 ? NULL : &compiles);
      }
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
      if (rebuilt) wp->stats->source_replays++;
      if (wp->killers && m->verdict == TMT_V_KILLED) wp->killers[i] = 1u | KILLED_IN_COPY | pool_flag(wp);
      note_repeated_compiles(wp, &compiles, m->file);
      wp_record_replay_locked(wp, m->duration_sec, build_sec, test_sec);
      save_verdict(wp, i);
      wp_record_progress_locked(wp, m->verdict);
      pthread_mutex_unlock(&wp->mu);
      continue;
    }

    bool shortcuts_ok = tmt_baseline_shortcuts_allowed(
        false, wp->base_ts->any_missing_fork_done || wp->base_ts->any_alive_fork_child || wp->base_ts->any_late_obs);
    const tmt_rt_slot *bslot = (m->site_id < TMT_RT_MAX_SITES) ? &wp->base_ts->slots[m->site_id] : NULL;
    if (!bslot || (!bslot->reached && bslot->count == 0)) {
      if (!wp->cfg->verify_unreached && shortcuts_ok) {
        m->verdict = TMT_V_UNREACHED;
        snprintf(m->evidence, sizeof(m->evidence), "observed");
        pthread_mutex_lock(&wp->mu);
        save_verdict(wp, i);
        wp_record_progress_locked(wp, m->verdict);
        pthread_mutex_unlock(&wp->mu);
        continue;
      }
    }

    /* F* verified interval / order-mask analysis (int + float/double) */
    bool provable_input_gap = false;
    if (shortcuts_ok && bslot && bslot->reached &&
        ((m->dom >= TMT_DOM_I32 && m->dom <= TMT_DOM_U64) ||
         m->dom == TMT_DOM_F64 || m->dom == TMT_DOM_F32)) {
      if (m->rule == TMT_RULE_CMP_BOUNDARY || m->rule == TMT_RULE_CMP_NEGATION) {
        if (TmtCInterval_eval_order_mask_agrees(m->orig_op, m->mut_op_or_mode, bslot->order_mask)) {
          provable_input_gap = true;
          if (m->rule == TMT_RULE_CMP_BOUNDARY && bslot->rhs_const &&
              m->dom >= TMT_DOM_I32 && m->dom <= TMT_DOM_U64) {
            char vbuf[64];
            format_val_from_rank(m->dom, bslot->last_rhs, vbuf, sizeof(vbuf));
            set_witness(m, vbuf);
          }
        }
      } else if (m->rule == TMT_RULE_INT_THRESHOLD && bslot->rhs_const &&
                 m->dom >= TMT_DOM_I32 && m->dom <= TMT_DOM_U64) {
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
          set_witness(m, wbuf);
          snprintf(m->interval_str, sizeof(m->interval_str), "[%s, %s]", lo_s, hi_s);
        } else if (plan.has_upper && param_rank == plan.upper_threshold) {
          provable_input_gap = true;
          char wbuf[64], lo_s[64], hi_s[64];
          format_val_from_rank(m->dom, plan.upper_witness, wbuf, sizeof(wbuf));
          format_val_from_rank(m->dom, plan.undist_lo, lo_s, sizeof(lo_s));
          format_val_from_rank(m->dom, plan.undist_hi, hi_s, sizeof(hi_s));
          set_witness(m, wbuf);
          snprintf(m->interval_str, sizeof(m->interval_str), "[%s, %s]", lo_s, hi_s);
        }
      }
    }

    if (provable_input_gap && wp->cfg->deterministic && !wp->cfg->verify_survivors) {
      m->verdict = TMT_V_INPUT_GAP;
      snprintf(m->evidence, sizeof(m->evidence), "observed");
      pthread_mutex_lock(&wp->mu);
      wp->stats->avoided_replays++;
      save_verdict(wp, i);
      wp_record_progress_locked(wp, m->verdict);
      pthread_mutex_unlock(&wp->mu);
      continue;
    }

    /* Probe replay (supports per-test-file selective execution with fail-fast kill) */
    bool use_tf = (wp->test_files != NULL && wp->test_file_count > 0 && wp->formatted_test_file_cmd != NULL);
    size_t tf_indices_stack[64];
    size_t *tf_indices = tf_indices_stack;
    size_t n_runs = 1;
    if (use_tf) {
      if (wp->test_file_count > 64) {
        tf_indices = (size_t *)malloc(wp->test_file_count * sizeof(size_t));
        if (!tf_indices) {
          m->verdict = TMT_V_ERROR;
          snprintf(m->evidence, sizeof(m->evidence), "replayed");
          snprintf(m->detail, sizeof(m->detail), "out of memory selecting test files");
          pthread_mutex_lock(&wp->mu);
          wp_record_progress_locked(wp, m->verdict);
          pthread_mutex_unlock(&wp->mu);
          continue;
        }
      }
      n_runs = 0;
      for (size_t ti = 0; ti < wp->test_file_count; ti++) {
        if (tfc_has_bit(&wp->test_files[ti], m->site_id) || wp->test_files[ti].has_missing_fork_done) {
          tf_indices[n_runs++] = ti;
        }
      }
      if (n_runs == 0) {
        if (wp->cfg->verify_unreached) {
          for (size_t ti = 0; ti < wp->test_file_count; ti++) tf_indices[n_runs++] = ti;
        } else {
          if (tf_indices != tf_indices_stack) free(tf_indices);
          m->verdict = TMT_V_UNREACHED;
          snprintf(m->evidence, sizeof(m->evidence), "observed");
          pthread_mutex_lock(&wp->mu);
          save_verdict(wp, i);
          wp_record_progress_locked(wp, m->verdict);
          pthread_mutex_unlock(&wp->mu);
          continue;
        }
      }
    }

    bool is_cmp_rule = (m->rule >= TMT_RULE_CMP_BOUNDARY && m->rule <= TMT_RULE_CMP_MARGIN);
    bool any_slot_diverged = false;
    bool any_slot_reached = false;
    bool any_missing_done = false;
    bool inc_grace = false, inc_force = false;
    double total_dur = 0.0;
    bool finalized = false;

    char env_mut[256];
    snprintf(env_mut, sizeof(env_mut), "TMT_C_MUTANT=%u:%016" PRIx64 ":%u:%u:%u:%u:%016" PRIx64,
             TMT_RT_ABI_VERSION, wp->manifest_bid, m->site_id, m->rule,
             m->mut_op_or_mode, m->is_unsigned ? 0u : 1u, m->param_u64);

    uint32_t killer = 1;
    for (size_t ri = 0; ri < n_runs && !finalized; ri++) {
      double trial_limit = wp->mutant_timeout;
      char env_tf[768] = {0};
      const char *cmd_str = wp->cfg->test_cmd;
      const char *run_label = wp->cfg->test_cmd;
      if (use_tf) {
        const test_file_cov *tf = &wp->test_files[tf_indices[ri]];
        killer = 2 + (uint32_t)tf_indices[ri];
        snprintf(env_tf, sizeof(env_tf), "TMT_TEST_FILE=%s", tf->rel_path);
        cmd_str = wp->formatted_test_file_cmd;
        run_label = tf->rel_path;
        trial_limit = replay_timeout(wp->cfg->timeout_sec, tf->baseline_sec);
        if (wp->cfg->progress && !wp->cfg->quiet) {
          fprintf(stderr, "[tmtc] %s selected test limit %.3fs (file %zu/%zu, baseline %.3fs)\n",
                  m->id, trial_limit, ri + 1, n_runs, tf->baseline_sec);
        }
      }

      char trial_dir[1280];
      snprintf(trial_dir, sizeof(trial_dir), "%s/trial-%zu-%zu", wp->workdir, i, ri);
      tmt_mkdir_p(trial_dir);

      char env_td[1400];
      snprintf(env_td, sizeof(env_td), "TMT_C_TRACE_DIR=%s", trial_dir);
      const char *trial_env[4];
      int tenv_n = 0;
      trial_env[tenv_n++] = env_td;
      trial_env[tenv_n++] = env_mut;
      if (env_tf[0]) trial_env[tenv_n++] = env_tf;
      trial_env[tenv_n] = NULL;

      tmt_proc_result r;
      int exec_rc = run_probe(wp, m, false, cmd_str, trial_env, trial_limit, &r);
      total_dur += r.elapsed_sec;

      if (tmt_runner_interrupted(&sig_code)) {
        rm_rf_dir(trial_dir);
        if (tf_indices != tf_indices_stack) free(tf_indices);
        pthread_mutex_lock(&wp->mu);
        wp->stats->interrupted = true;
        wp->stats->interrupted_code = sig_code;
        m->verdict = TMT_V_UNEVALUATED;
        pthread_mutex_unlock(&wp->mu);
        goto worker_done;
      }

      if (exec_rc != 0 || r.spawn_failed) {
        rm_rf_dir(trial_dir);
        m->verdict = TMT_V_ERROR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        tmt_process_failure(m->detail, "trial", &r);
        finalized = true;
        break;
      }

      trace_summary ts;
      trace_summary_init_target(&ts, m->site_id);
      collect_trace_dir(trial_dir, wp->manifest_bid, r.stderr_tail, r.saw_rt_err, &ts);

      bool slot_diverged = (ts.target_slot.diverged != 0) || ts.any_diverged_event;
      bool slot_reached = (ts.target_slot.reached != 0) || ts.any_reached_event;
      bool slot_overflow = (ts.target_slot.overflow_hit != 0) || ts.any_overflow_event;
      if (slot_diverged) any_slot_diverged = true;
      if (slot_reached) any_slot_reached = true;
      if (ts.any_missing_done || ts.done_count == 0 || ts.any_alive_fork_child) any_missing_done = true;

      tmt_replay_pre_action pre = tmt_replay_classify_pre(
          ts.any_error_marker, ts.any_corrupt_done, ts.any_overflow_or_reentrant,
          ts.expected_build_starts, r.timed_out, r.term_sig, r.exit_code,
          ts.any_missing_done || ts.any_alive_fork_child, ts.done_count, slot_overflow,
          m->rule == TMT_RULE_CMP_MARGIN);
      if (pre == TMT_RPRE_INTEGRITY_ERROR) {
        m->verdict = TMT_V_ERROR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        snprintf(m->detail, sizeof(m->detail), "trace integrity failure during trial (another build or test in this tree?)");
        if (wp->cfg->trial_stderr) tmt_append_labeled_stderr(m->detail, &r, "trial ");
        finalized = true;
      } else if (pre == TMT_RPRE_MISSING_DONE_PASS) {
        m->verdict = TMT_V_ERROR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        snprintf(m->detail, sizeof(m->detail), "missing .done trace on passing trial");
        finalized = true;
      } else if (pre == TMT_RPRE_NON_VIABLE) {
        m->verdict = TMT_V_NON_VIABLE;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        snprintf(m->detail, sizeof(m->detail), "variable RHS reached domain endpoint");
        finalized = true;
      } else if (r.timed_out) {
        inc_grace = r.grace_exited;
        inc_force = r.forced_kill;
        if (wp->cfg->timeout_as_killed && (slot_diverged || (!is_cmp_rule && slot_reached))) {
          bool ok_kill = slot_diverged;
          if (!ok_kill) {
            tmt_proc_result ctrl_r;
            const char *ctrl_env[2] = { env_tf[0] ? env_tf : NULL, NULL };
            int crc = run_probe(wp, m, true, cmd_str, ctrl_env, trial_limit, &ctrl_r);
            ok_kill = (crc == 0 && !ctrl_r.spawn_failed && ctrl_r.exit_code == 0 && !ctrl_r.timed_out);
            if (ok_kill) trust_kills(wp, killer);
          }
          if (ok_kill) {
            m->verdict = TMT_V_KILLED;
            snprintf(m->evidence, sizeof(m->evidence), "timeout-killed");
            snprintf(m->timeout_evidence, sizeof(m->timeout_evidence), "%s", slot_diverged ? "diverged" : "reached");
            snprintf(m->killed_by, sizeof(m->killed_by), "%s", run_label);
          } else {
            m->verdict = TMT_V_TIMEOUT;
            snprintf(m->evidence, sizeof(m->evidence), "replayed");
          }
        } else {
          m->verdict = TMT_V_TIMEOUT;
          snprintf(m->evidence, sizeof(m->evidence), "replayed");
        }
        finalized = true;
      } else if (r.term_sig != 0 || r.exit_code != 0) {
        int cls = tmt_classify_test_exit(wp->cfg, r.exit_code, r.term_sig, r.resource_error);
        if (cls == TMT_TEST_EXIT_ERROR) {
          m->verdict = TMT_V_ERROR;
          snprintf(m->evidence, sizeof(m->evidence), "replayed");
          if (r.resource_error) {
            snprintf(m->detail, sizeof(m->detail), "test resource failure (exit=%d): %s", r.exit_code, r.resource_error);
          } else if (r.term_sig == SIGKILL || (!r.term_sig && r.exit_code == 137)) {
            snprintf(m->detail, sizeof(m->detail), "test stopped by SIGKILL or exit 137 (possible resource limit)");
          } else if (r.term_sig != 0) {
            snprintf(m->detail, sizeof(m->detail), "test stopped by signal=%d (not in --test-killed-exit)", r.term_sig);
          } else if (r.exit_code == 126 || r.exit_code == 127) {
            snprintf(m->detail, sizeof(m->detail), "test command failed to execute (exit=%d)", r.exit_code);
          } else if (wp->cfg->has_test_killed_exit) {
            snprintf(m->detail, sizeof(m->detail), "test exit=%d is not in --test-killed-exit", r.exit_code);
          } else {
            snprintf(m->detail, sizeof(m->detail), "test exit=%d matched --test-error-exit", r.exit_code);
          }
          if (wp->cfg->trial_stderr) tmt_append_trial_stderr(m->detail, &r);
          finalized = true;
        } else if (slot_diverged) {
          m->verdict = TMT_V_KILLED;
          snprintf(m->evidence, sizeof(m->evidence), r.term_sig != 0 ? "replayed-crash" : "replayed");
          snprintf(m->killed_by, sizeof(m->killed_by), "%s", run_label);
          finalized = true;
          if (wp->cfg->trial_stderr) {
            snprintf(m->detail, sizeof(m->detail), "test exit=%d signal=%d reached=%d", r.exit_code, r.term_sig, slot_reached);
            tmt_append_trial_stderr(m->detail, &r);
          }
        } else if (!is_cmp_rule && slot_reached) {
          char recheck_dir[1280];
          snprintf(recheck_dir, sizeof(recheck_dir), "%s/recheck-%zu-%zu", wp->workdir, i, ri);
          tmt_mkdir_p(recheck_dir);
          char env_rtd[1400];
          snprintf(env_rtd, sizeof(env_rtd), "TMT_C_TRACE_DIR=%s", recheck_dir);
          const char *recheck_env[4];
          int renv_n = 0;
          recheck_env[renv_n++] = env_rtd;
          recheck_env[renv_n++] = env_mut;
          if (env_tf[0]) recheck_env[renv_n++] = env_tf;
          recheck_env[renv_n] = NULL;
          tmt_proc_result ctrl_r, mut_r2;
          const char *ctrl_env[2] = { env_tf[0] ? env_tf : NULL, NULL };
          int crc = run_probe(wp, m, true, cmd_str, ctrl_env, trial_limit, &ctrl_r);
          if (crc == 0 && !ctrl_r.spawn_failed && ctrl_r.exit_code == 0 && ctrl_r.term_sig == 0 && !ctrl_r.timed_out) {
            trust_kills(wp, killer);
          }
          int mrc = run_probe(wp, m, false, cmd_str, recheck_env, trial_limit, &mut_r2);
          trace_summary ts2;
          trace_summary_init_target(&ts2, m->site_id);
          collect_trace_dir(recheck_dir, wp->manifest_bid, mut_r2.stderr_tail, mut_r2.saw_rt_err, &ts2);
          bool r2_corrupt = (crc != 0 || ctrl_r.spawn_failed || mrc != 0 || mut_r2.spawn_failed) ||
                            ts2.any_error_marker || ts2.any_corrupt_done ||
                            ts2.any_overflow_or_reentrant || ts2.expected_build_starts == 0;
          bool r2_reached = !r2_corrupt && ((ts2.target_slot.reached != 0) || ts2.any_reached_event);
          rm_rf_dir(recheck_dir);

          if (r2_corrupt) {
            m->verdict = TMT_V_ERROR;
            snprintf(m->evidence, sizeof(m->evidence), "replayed");
            if (crc != 0 || ctrl_r.spawn_failed) {
              tmt_process_failure(m->detail, "serial recheck control", &ctrl_r);
            } else if (mrc != 0 || mut_r2.spawn_failed) {
              tmt_process_failure(m->detail, "serial recheck mutant", &mut_r2);
            } else {
              snprintf(m->detail, sizeof(m->detail),
                       "trace integrity failure during serial recheck (starts=%d expected_build=%d corrupt=%d err=%d ovf=%d)",
                       ts2.start_count, ts2.expected_build_starts, ts2.any_corrupt_done,
                       ts2.any_error_marker, ts2.any_overflow_or_reentrant);
            }
          } else if (mut_r2.timed_out) {
            inc_grace = mut_r2.grace_exited;
            inc_force = mut_r2.forced_kill;
            if (wp->cfg->timeout_as_killed && ctrl_r.exit_code == 0 && !ctrl_r.timed_out && r2_reached) {
              m->verdict = TMT_V_KILLED;
              snprintf(m->evidence, sizeof(m->evidence), "timeout-killed");
              snprintf(m->timeout_evidence, sizeof(m->timeout_evidence), "reached");
              snprintf(m->killed_by, sizeof(m->killed_by), "%s (confirmed)", run_label);
            } else {
              m->verdict = TMT_V_TIMEOUT;
              snprintf(m->evidence, sizeof(m->evidence), "replayed");
            }
          } else if (ctrl_r.exit_code == 0 && !ctrl_r.timed_out && (mut_r2.term_sig != 0 || mut_r2.exit_code != 0) && r2_reached) {
            int cls2 = tmt_classify_test_exit(wp->cfg, mut_r2.exit_code, mut_r2.term_sig, mut_r2.resource_error);
            if (cls2 == TMT_TEST_EXIT_ERROR) {
              m->verdict = TMT_V_ERROR;
              snprintf(m->evidence, sizeof(m->evidence), "replayed");
              if (mut_r2.resource_error) {
                snprintf(m->detail, sizeof(m->detail), "test resource failure (exit=%d): %s", mut_r2.exit_code, mut_r2.resource_error);
              } else if (mut_r2.term_sig == SIGKILL || (!mut_r2.term_sig && mut_r2.exit_code == 137)) {
                snprintf(m->detail, sizeof(m->detail), "test stopped by SIGKILL or exit 137 (possible resource limit)");
              } else if (mut_r2.term_sig != 0) {
                snprintf(m->detail, sizeof(m->detail), "test stopped by signal=%d (not in --test-killed-exit)", mut_r2.term_sig);
              } else if (mut_r2.exit_code == 126 || mut_r2.exit_code == 127) {
                snprintf(m->detail, sizeof(m->detail), "test command failed to execute (exit=%d)", mut_r2.exit_code);
              } else if (wp->cfg->has_test_killed_exit) {
                snprintf(m->detail, sizeof(m->detail), "test exit=%d is not in --test-killed-exit", mut_r2.exit_code);
              } else {
                snprintf(m->detail, sizeof(m->detail), "test exit=%d matched --test-error-exit", mut_r2.exit_code);
              }
            } else {
              m->verdict = TMT_V_KILLED;
              snprintf(m->evidence, sizeof(m->evidence), mut_r2.term_sig != 0 ? "replayed-crash" : "replayed");
              snprintf(m->killed_by, sizeof(m->killed_by), "%s (confirmed)", run_label);
            }
          } else {
            m->verdict = (ctrl_r.exit_code != 0) ? TMT_V_ERROR : TMT_V_UNSTABLE;
            snprintf(m->evidence, sizeof(m->evidence), "replayed");
            snprintf(m->detail, sizeof(m->detail), "failure did not reproduce cleanly against control");
          }
          if (!crc && !mrc && !ctrl_r.spawn_failed && !mut_r2.spawn_failed &&
              (m->verdict == TMT_V_ERROR || m->verdict == TMT_V_UNSTABLE || wp->cfg->trial_stderr)) {
            size_t used = strlen(m->detail);
            snprintf(m->detail + used, sizeof(m->detail) - used,
                     "%scontrol exit=%d signal=%d; recheck exit=%d signal=%d reached=%d",
                     used ? "; " : "", ctrl_r.exit_code, ctrl_r.term_sig, mut_r2.exit_code, mut_r2.term_sig,
                     !!(ts2.target_slot.reached || ts2.any_reached_event));
          }
          if (wp->cfg->trial_stderr) {
            bool control_failed = crc != 0 || ctrl_r.spawn_failed || ctrl_r.exit_code != 0 ||
                                  ctrl_r.term_sig != 0 || ctrl_r.timed_out;
            if (control_failed && ctrl_r.stderr_tail[0]) {
              tmt_append_labeled_stderr(m->detail, &ctrl_r, "control ");
            } else {
              tmt_append_labeled_stderr(m->detail, &mut_r2, "recheck ");
            }
          }
          trace_summary_free(&ts2);
          finalized = true;
        } else {
          m->verdict = TMT_V_UNSTABLE;
          snprintf(m->evidence, sizeof(m->evidence), "replayed");
          snprintf(m->detail, sizeof(m->detail), "abnormal exit without proven divergence; exit=%d signal=%d reached=%d",
                   r.exit_code, r.term_sig, slot_reached);
          if (wp->cfg->trial_stderr) tmt_append_trial_stderr(m->detail, &r);
          finalized = true;
        }
      } else if (ts.any_missing_done || ts.done_count == 0 || ts.any_alive_fork_child) {
        m->verdict = TMT_V_ERROR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        snprintf(m->detail, sizeof(m->detail),
                 ts.any_alive_fork_child ? "alive un-exec'd fork child remained on passing trial"
                                         : "missing .done trace on passing trial");
        finalized = true;
      }

      trace_summary_free(&ts);
      rm_rf_dir(trial_dir);
    }

    if (tf_indices != tf_indices_stack) free(tf_indices);
    m->duration_sec = total_dur;

    if (!finalized) {
      if (any_missing_done) {
        m->verdict = TMT_V_ERROR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
        snprintf(m->detail, sizeof(m->detail), "missing .done trace on passing trial");
      } else if ((provable_input_gap || (tmt_probe_shows_change(m->rule) && any_slot_reached)) && !any_slot_diverged) {
        m->verdict = TMT_V_INPUT_GAP;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      } else if (any_slot_diverged) {
        m->verdict = TMT_V_ASSERTION_GAP;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      } else if (!any_slot_reached) {
        m->verdict = TMT_V_UNREACHED;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      } else {
        m->verdict = TMT_V_PROBED_SURVIVOR;
        snprintf(m->evidence, sizeof(m->evidence), "replayed");
      }
    }

    pthread_mutex_lock(&wp->mu);
    wp->stats->probe_replays++;
    if (wp->killers && m->verdict == TMT_V_KILLED) wp->killers[i] = killer | pool_flag(wp);
    if (inc_grace) wp->stats->grace_exited++;
    if (inc_force) wp->stats->forced_kills++;
    save_verdict(wp, i);
    wp_record_progress_locked(wp, m->verdict);
    pthread_mutex_unlock(&wp->mu);
  }
worker_done:
  return NULL;
}

/* Judges, one at a time, the mutants that have no verdict yet */
static void run_serial_pass(worker_pool *wp, const char *label) {
  size_t total = 0, rebuilt = 0;
  for (size_t j = 0; j < wp->mutants->count; j++) {
    const tmt_mutant *m = &wp->mutants->items[j];
    if (m->verdict != 0 || (wp->equiv_rep && wp->equiv_rep[j] >= 0)) continue;
    total++;
    rebuilt += judged_in_copy(wp, m);
  }
  double start = tmt_now_sec();
  wp->next_idx = 0;
  wp->progress_stop = false;
  wp->progress_label = label;
  wp->progress_start_sec = start;
  wp->progress_last_sec = start;
  wp->progress_total = total;
  wp->source_total = rebuilt;
  wp->source_done = 0;
  wp->jobs = 1;
  wp->progress_completed = 0;
  wp->progress_killed = 0;
  wp->progress_survived = 0;
  wp->progress_unreached = 0;
  wp->progress_other = 0;
  wp->progress_last_emitted_completed = 0;
  wp->progress_emitted = 0;
  pthread_mutex_init(&wp->mu, NULL);
  wp_init_progress_cond(&wp->progress_cond, &wp->progress_cond_monotonic);
  pthread_t prog_tid;
  bool prog_started = !wp->cfg->quiet && total > 0 && wp->progress_interval_sec > 0.0 &&
                      pthread_create(&prog_tid, NULL, progress_monitor_fn, wp) == 0;
  eval_worker_fn(wp);
  if (prog_started) {
    pthread_mutex_lock(&wp->mu);
    wp->progress_stop = true;
    pthread_cond_signal(&wp->progress_cond);
    pthread_mutex_unlock(&wp->mu);
    pthread_join(prog_tid, NULL);
  }
  pthread_cond_destroy(&wp->progress_cond);
  pthread_mutex_destroy(&wp->mu);
}

/* Whether a pool of workers killed mutant j by the given path (in a build copy or by its probe) and nothing
   confirmed that since. Those a control and a second run repeated at once count when confirmed_too */
static bool killed_in_pool(const worker_pool *wp, size_t j, bool in_copy, bool confirmed_too) {
  uint32_t k = wp->killers[j];
  return (k & KILLED_IN_POOL) && ((k & KILLED_IN_COPY) != 0) == in_copy &&
         (confirmed_too || !strstr(wp->mutants->items[j].killed_by, " (confirmed)"));
}

/* Clears every step-th of those verdicts for the next serial pass. Returns how many, marked in picked */
static size_t pick_kills(worker_pool *wp, bool in_copy, bool confirmed_too, size_t step, bool *picked) {
  size_t seen = 0, n = 0;
  for (size_t j = 0; j < wp->mutants->count; j++) {
    if (!killed_in_pool(wp, j, in_copy, confirmed_too) || seen++ % step != 0) continue;
    tmt_mutant *m = &wp->mutants->items[j];
    if (picked) picked[j] = true;
    n++;
    wp->killers[j] = 0;
    m->verdict = 0;
    m->evidence[0] = m->detail[0] = m->killed_by[0] = m->timeout_evidence[0] = '\0';
  }
  return n;
}

/* Judges what was picked, one at a time. Returns how many of all picked so far are no kills on their own */
static size_t rejudge_picked(worker_pool *wp, const bool *picked) {
  size_t changed = 0;
  run_serial_pass(wp, "recheck-progress");
  for (size_t j = 0; j < wp->mutants->count; j++) changed += picked[j] && wp->mutants->items[j].verdict != TMT_V_KILLED;
  return changed;
}

enum { RECHECK_AT_LEAST = 8 };

/* Every how many of the kills one is judged again: all of a few, else a sample that takes about a fifth
   of the pool's time */
static size_t recheck_step(size_t kills, int njobs) {
  size_t sample = 3 + kills / (size_t)(5 * njobs);
  if (sample < RECHECK_AT_LEAST) sample = RECHECK_AT_LEAST;
  return sample >= kills ? 1 : kills / sample;
}

/* Tests that run side by side share the project directory, ports, /tmp and the like, also those in build
   copies: a kill may be another trial's doing. A sample of the kills is judged again alone, and all of
   them once one of the sample proves false. When the tests write to the project, which the trials of
   probes share, all kills of probes are judged again at once. */
static void recheck_parallel_kills(worker_pool *wp, int njobs, bool tests_write) {
  size_t probes = 0, copies = 0;
  for (size_t j = 0; wp->killers && j < wp->mutants->count; j++) {
    probes += killed_in_pool(wp, j, false, tests_write);
    copies += killed_in_pool(wp, j, true, true);
  }
  size_t kills = probes + copies;
  if (!kills) return;
  bool *picked = calloc(wp->mutants->count, sizeof(*picked));
  if (!picked) {
    /* Without a bitmap we cannot tell whether the sample held. Recheck the entire pool. */
    pick_kills(wp, false, true, 1, NULL);
    pick_kills(wp, true, true, 1, NULL);
    run_serial_pass(wp, "recheck-progress");
    return;
  }
  size_t again = pick_kills(wp, false, tests_write, tests_write ? 1 : recheck_step(probes, njobs), picked) +
                 pick_kills(wp, true, true, recheck_step(copies, njobs), picked);
  if (!wp->cfg->quiet) {
    fprintf(stderr, "[tmtc] judging %zu of %zu kill(s) of the %d workers again, one at a time (%s)\n", again, kills, njobs,
            tests_write && probes ? "the tests write files in the project, which trials side by side share"
                                  : "a check that trials side by side do not disturb each other");
  }
  size_t changed = rejudge_picked(wp, picked);
  if (changed > 0 && !wp->stats->interrupted) {
    size_t rest = pick_kills(wp, false, true, 1, picked) + pick_kills(wp, true, true, 1, picked);
    if (!wp->cfg->quiet && rest > 0) {
      fprintf(stderr, "[tmtc] %zu of %zu kill(s) did not repeat alone; judging the other %zu again as well\n", changed, again, rest);
    }
    if (rest > 0) changed = rejudge_picked(wp, picked);
  }
  if (!wp->stats->interrupted && !wp->cfg->quiet) {
    if (changed > 0) {
      fprintf(stderr, "[tmtc] note: %zu kill(s) of the parallel run were not repeated alone; the verdicts of the serial run "
                      "count. The tests disturb each other: use --jobs 1\n", changed);
    } else if (again < kills) {
      fprintf(stderr, "[tmtc] note: all %zu repeated; the other %zu kill(s) were judged by the parallel run only "
                      "(--jobs 1 judges every mutant alone)\n", again, kills - again);
    }
  }
  free(picked);
}

/* Nothing is left to check of what killer (without its flags) killed */
static void confirm_kills_of(worker_pool *wp, uint32_t killer) {
  for (size_t j = 0; j < wp->mutants->count; j++) {
    if ((wp->killers[j] & ~KILL_FLAGS) == killer) confirm_kill(wp, j);
  }
}

/* A trial can leave behind what fails every test after it (a data file its failure kept it from
   removing, a server on a port): each of those would pass for a kill. The unmutated tests run once
   more at the end; when they fail, the kills since they last passed are not known to be kills. Only
   when they pass do those kills reach the checkpoint. */
static void check_after_kills(worker_pool *wp, tmt_stats *stats) {
  const tmt_config *cfg = wp->cfg;
  for (uint32_t killer = 1; wp->killers && killer < 2 + wp->test_file_count; killer++) {
    size_t held = 0;
    for (size_t j = 0; j < wp->mutants->count; j++) held += (wp->killers[j] & ~KILL_FLAGS) == killer;
    if (held == 0) continue;
    char env_tf[768] = "";
    const char *cmd = cfg->test_cmd, *label = cfg->test_cmd;
    if (killer >= 2) {
      label = wp->test_files[killer - 2].rel_path;
      snprintf(env_tf, sizeof(env_tf), "TMT_TEST_FILE=%s", label);
      cmd = wp->formatted_test_file_cmd;
    }
    const char *env[2] = { env_tf[0] ? env_tf : NULL, NULL };
    tmt_proc_result r;
    int rc = tmt_runner_exec(NULL, cmd, wp->abs_proj, env, cfg->baseline_timeout_sec, cfg->kill_grace_sec, cfg->network_none, &r);
    if (tmt_runner_interrupted(NULL)) return; /* the caller reports the run interrupted */
    if (rc == 0 && !r.spawn_failed && !r.timed_out && r.exit_code == 0 && r.term_sig == 0) {
      confirm_kills_of(wp, killer);
      continue;
    }
    char clean[200];
    tmt_sanitize_terminal(label, clean, sizeof(clean));
    snprintf(stats->incomplete_reason, sizeof(stats->incomplete_reason),
             "the unmutated tests (%s) fail after the mutants (exit=%d signal=%d): a trial left something behind that "
             "fails the tests after it, so %zu kill(s) are not certain. Make the test command clean up before it starts",
             clean, r.exit_code, r.term_sig, held);
    fprintf(stderr, "targeted-mutation-c: error: %s\n", stats->incomplete_reason);
    for (size_t j = 0; j < wp->mutants->count; j++) {
      tmt_mutant *m = &wp->mutants->items[j];
      if ((wp->killers[j] & ~KILL_FLAGS) != killer || m->verdict != TMT_V_KILLED) continue;
      m->verdict = TMT_V_UNSTABLE;
      m->killed_by[0] = m->timeout_evidence[0] = '\0';
      snprintf(m->detail, sizeof(m->detail), "the unmutated tests failed after the mutants: an earlier trial may have "
                                             "caused this kill");
      save_verdict(wp, j);
    }
  }
}

/* A number that changes when a file below dir is written, made or removed: a file made and removed again
   changes its directory's time */
static uint64_t tree_stamp(const char *dir, const char *workdir, int depth) {
  struct stat st;
  uint64_t sum = 0;
  DIR *d = depth < 32 ? opendir(dir) : NULL;
  if (!d) return 0;
  struct dirent *de;
  if (fstat(dirfd(d), &st) == 0) {
    sum += (uint64_t)TMT_STAT_MTIME(st).tv_sec * 1000003u + (uint64_t)TMT_STAT_MTIME(st).tv_nsec;
  }
  while ((de = readdir(d)) != NULL) {
    char path[PATH_MAX];
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    if (depth == 0 && (strcmp(de->d_name, ".git") == 0 || strcmp(de->d_name, ".tmt-c-work") == 0)) continue;
    int n = snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
    if (n <= 0 || (size_t)n >= sizeof(path) || strcmp(path, workdir) == 0 || lstat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      sum += tree_stamp(path, workdir, depth + 1);
    } else {
      uint64_t id[4] = { (uint64_t)st.st_ino, (uint64_t)st.st_size, (uint64_t)TMT_STAT_MTIME(st).tv_sec,
                         (uint64_t)TMT_STAT_MTIME(st).tv_nsec };
      sum += tmt_fnv1a64((const char *)id, sizeof(id));
    }
  }
  closedir(d);
  return sum;
}

/* ---- Build copies: one source mutant compiled into several objects (see tmt_merge_policy.h) ---- */

/* Copies are recognised by source position and replacement. The ID is not part of the key: a
   conditionally compiled earlier expression shifts the occurrence number (hence the ID) per copy. */
static int cmp_source_mutant_key(const tmt_mutant *a, const tmt_mutant *b) {
  int c = strcmp(a->file, b->file);
  if (c != 0) return c;
  if (a->start_off != b->start_off) return a->start_off < b->start_off ? -1 : 1;
  if (a->end_off != b->end_off) return a->end_off < b->end_off ? -1 : 1;
  if (a->rule != b->rule) return a->rule < b->rule ? -1 : 1;
  /* The replacement text is cut at its buffer: two thresholds of a long expression differ only here */
  if (a->param_u64 != b->param_u64) return a->param_u64 < b->param_u64 ? -1 : 1;
  if (a->mut_op_or_mode != b->mut_op_or_mode) return a->mut_op_or_mode < b->mut_op_or_mode ? -1 : 1;
  return strcmp(a->replacement, b->replacement);
}

static const tmt_mutant_list *g_copy_sort_list;

static int cmp_copy_index(const void *pa, const void *pb) {
  size_t ia = *(const size_t *)pa, ib = *(const size_t *)pb;
  int c = cmp_source_mutant_key(&g_copy_sort_list->items[ia], &g_copy_sort_list->items[ib]);
  if (c != 0) return c;
  return ia < ib ? -1 : (ia > ib ? 1 : 0);
}

/* Indices ordered so that copies of one source mutant are adjacent (original order within a group) */
static size_t *sorted_copy_indices(const tmt_mutant_list *mutants) {
  size_t *order = (size_t *)malloc(mutants->count * sizeof(size_t));
  if (!order) return NULL;
  for (size_t i = 0; i < mutants->count; i++) order[i] = i;
  g_copy_sort_list = mutants;
  qsort(order, mutants->count, sizeof(size_t), cmp_copy_index);
  g_copy_sort_list = NULL;
  return order;
}

static size_t copy_group_end(const tmt_mutant_list *mutants, const size_t *order, size_t begin) {
  size_t end = begin + 1;
  while (end < mutants->count &&
         cmp_source_mutant_key(&mutants->items[order[begin]], &mutants->items[order[end]]) == 0) {
    end++;
  }
  return end;
}

static void remove_dropped_mutants(tmt_mutant_list *mutants, const bool *dropped) {
  size_t kept = 0;
  for (size_t i = 0; i < mutants->count; i++) {
    if (dropped[i]) continue;
    if (kept != i) mutants->items[kept] = mutants->items[i];
    kept++;
  }
  mutants->count = kept;
}

/* More than there are reasons: six of tmt_switch_refusal, two of tmt-cc's, and none */
#define TMT_UNSWITCHED_REASONS 12

/* Mutants of the default rules whose operator cannot be switched at run time, by reason */
typedef struct {
  size_t total, held;
  struct { char why[64]; size_t n; } by[TMT_UNSWITCHED_REASONS];
} tmt_unswitched_count;

/* Marks the mutants [first, count) of a site without its switch with the reason. They are judged by rebuilding
   the source, which takes --test-cmd: without one they are left out of the score rather than ending a run that
   only has --test-file-cmd */
static void note_unswitched(const tmt_config *cfg, const tmt_site *s, tmt_mutant_list *mutants, size_t first,
                            tmt_unswitched_count *n) {
  if (s->probe_eligible || s->ignored) return;
  /* A comparison only where the compiler decides it or tmt-cc took its probe away: the other reasons are as old as they are, and end such a run */
  if (!tmt_rule_is_switched(s->rule) && s->rule != TMT_RULE_LOGICAL_OP &&
      strcmp(s->skip_reason, "const-expr") != 0 && strcmp(s->skip_reason, "probe-slots") != 0 &&
      strcmp(s->skip_reason, "probe-not-compiled") != 0) return;
  /* Without a reason: in a header, say, where comparisons have no probe either */
  const char *why = s->skip_reason[0] ? s->skip_reason : "no-probe";
  const bool can_rebuild = cfg->test_cmd[0] || cfg->report_only;
  if (!s->skip_reason[0] && can_rebuild) return;
  uint8_t k = 0;
  while (k < TMT_UNSWITCHED_REASONS - 1 && n->by[k].why[0] && strcmp(n->by[k].why, why) != 0) k++;
  snprintf(n->by[k].why, sizeof(n->by[k].why), "%s", why);
  for (size_t i = first; i < mutants->count; i++) {
    tmt_mutant *m = &mutants->items[i];
    if (m->verdict != 0) continue;
    m->unswitched = (uint8_t)(k + 1u);
    if (can_rebuild) continue;
    m->verdict = TMT_V_NON_VIABLE;
    snprintf(m->evidence, sizeof(m->evidence), "static");
    snprintf(m->detail, sizeof(m->detail), "cannot be switched at run time (%s); judging it by a rebuild needs --test-cmd",
             why);
  }
}

/* Counts one mutant the run took */
static void count_unswitched(const tmt_mutant *m, tmt_unswitched_count *n) {
  if (!m->unswitched) return;
  n->total++;
  n->held += m->verdict == TMT_V_NON_VIABLE;
  n->by[m->unswitched - 1u].n++;
}

static void report_unswitched(const tmt_config *cfg, const tmt_unswitched_count *n) {
  if (!n->total || cfg->quiet) return;
  fprintf(stderr, "[tmtc] %zu mutant(s) cannot be switched at run time and %s:", n->total,
          n->held ? "need --test-cmd to be judged by a rebuild (left out of the score)" : "are judged by rebuilding the source");
  const char *sep = "";
  for (size_t k = 0; k < TMT_UNSWITCHED_REASONS; k++) {
    if (!n->by[k].n) continue;
    fprintf(stderr, "%s %s %zu", sep, n->by[k].why, n->by[k].n);
    sep = ",";
  }
  fprintf(stderr, "\n");
}

static bool mutant_uses_source_replay(const tmt_mutant *m, bool is_source_only) {
  return !m->probe_eligible || is_source_only || m->rule == TMT_RULE_PR_REVERT;
}

/* Probe binaries use the build inputs. Replays use the later, frozen copy. */
static void hash_mutant_sources(tmt_mutant_list *mutants, const char *root, bool source_only) {
  const tmt_mutant *last = NULL;
  for (size_t i = 0; i < mutants->count; i++) {
    tmt_mutant *m = &mutants->items[i];
    if (!mutant_uses_source_replay(m, source_only)) continue;
    if (last && !strcmp(m->file, last->file)) {
      memcpy(m->source_sha256, last->source_sha256, sizeof(m->source_sha256));
      continue;
    }
    last = m;
    if (!root) {
      m->source_sha256[0] = 0;
      continue;
    }
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", root, m->file);
    int fd = n < 0 || (size_t)n >= sizeof(path) ? -1 : open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || tmt_sha256_fd_hex(fd, m->source_sha256, tmt_runner_interrupted))
      m->source_sha256[0] = 0;
    if (fd >= 0) close(fd);
  }
}

static bool mutant_baseline_reached(const tmt_mutant *m, const trace_summary *base_ts) {
  if (m->site_id >= TMT_RT_MAX_SITES) return false;
  const tmt_rt_slot *slot = &base_ts->slots[m->site_id];
  return slot->reached || slot->count > 0;
}

static bool mutant_list_has_build_copies(const tmt_mutant_list *mutants) {
  if (mutants->count < 2) return false;
  size_t *order = sorted_copy_indices(mutants);
  if (!order) return true; /* cannot tell: assume the stricter requirements apply */
  bool found = false;
  for (size_t i = 1; i < mutants->count && !found; i++) {
    /* An ignored source is not judged, however many objects hold it */
    found = mutants->items[order[i]].verdict != TMT_V_IGNORED &&
            cmp_source_mutant_key(&mutants->items[order[i - 1]], &mutants->items[order[i]]) == 0;
  }
  free(order);
  return found;
}

/* Pick the one copy of a group that is evaluated. *force_source is set when a probe on a single
   copy would not equal the source mutation (see tmt_merge_policy.h). base_ts == NULL: no baseline
   was taken (the run already failed), keep the first copy as it is. */
static size_t pick_copy_to_evaluate(const tmt_mutant_list *mutants, const size_t *group, size_t n,
                                    const trace_summary *base_ts, bool reach_trusted,
                                    bool verify_unreached, bool is_source_only, bool *force_source) {
  *force_source = false;
  /* Already decided (tmt:ignore, checkpoint) or evaluated by rebuilding the source anyway */
  for (size_t k = 0; k < n; k++) {
    const tmt_mutant *m = &mutants->items[group[k]];
    if (m->verdict != 0 || mutant_uses_source_replay(m, is_source_only)) return k;
  }
  if (!base_ts) return 0;
  uint32_t reached = 0;
  size_t first_reached = 0;
  for (size_t k = 0; k < n; k++) {
    if (!mutant_baseline_reached(&mutants->items[group[k]], base_ts)) continue;
    if (reached == 0) first_reached = k;
    reached++;
  }
  int plan = tmt_copy_plan(reached, reach_trusted, verify_unreached);
  if (plan == TMT_COPY_PLAN_PROBE_REACHED) return first_reached;
  if (plan == TMT_COPY_PLAN_SOURCE_REPLAY) *force_source = true;
  return 0;
}

#define MARGIN_RECHECK "Use --source-only --rule comparison-margin --no-test-files to rebuild all copies, or probe one executable at a time. Keep the same --lines."

static void require_source_copy(tmt_mutant *m) {
  if (m->rule == TMT_RULE_CMP_MARGIN) {
    /* The probe refuses a margin at the type's limit at run time; rewritten source would wrap
       or overflow there instead, so this rule cannot be judged by a rebuild */
    m->verdict = TMT_V_NON_VIABLE;
    snprintf(m->evidence, sizeof(m->evidence), "static");
    snprintf(m->detail, sizeof(m->detail),
             "variable-margin probe not evaluated across copies. " MARGIN_RECHECK);
  } else {
    m->probe_eligible = 0;
    m->uses_source_replay = 1;
  }
}

/* A translation unit including the original C file has no probe for that
   copy. No trace can establish that the copy was unused. Mutants have
   already been sorted by file, so check the include graph once per file. */
static void check_included_sources(tmt_mutant_list *mutants, const char *abs_proj,
                                   const char *workdir, uint64_t build_id, bool quiet) {
  size_t count = 0;
  tmt_header_context *contexts = tmt_header_contexts_load(workdir, build_id, &count, NULL);
  const char *previous = NULL;
  bool included = false;
  for (size_t i = 0; i < mutants->count; i++) {
    tmt_mutant *m = &mutants->items[i];
    if (m->verdict || !m->probe_eligible) continue;
    if (!previous || strcmp(previous, m->file) != 0) {
      previous = m->file;
      included = false;
      char path[PATH_MAX], resolved[PATH_MAX];
      int n = snprintf(path, sizeof(path), "%s/%s", abs_proj, m->file);
      if (n < 0 || (size_t)n >= sizeof(path) || !realpath(path, resolved)) continue;
      for (size_t k = 0; k < count; k++) {
        if (strcmp(contexts[k].source, resolved) == 0 || cmake_configure_probe(&contexts[k])) continue;
        if (!tmt_header_context_find(&contexts[k], 1, resolved)) continue;
        included = true;
        if (!quiet) {
          char clean[512];
          tmt_sanitize_terminal(m->file, clean, sizeof(clean));
          fprintf(stderr, "[tmtc] %s is also included by another translation unit; using source replay for shared mutations\n", clean);
        }
        break;
      }
    }
    if (included) require_source_copy(m);
  }
  for (size_t k = 0; !quiet && k < count; k++) {
    if (!contexts[k].incomplete) continue;
    char clean[512];
    tmt_sanitize_terminal(contexts[k].source, clean, sizeof(clean));
    fprintf(stderr, "[tmtc] warning: incomplete include graph for %s. Probes may miss uninstrumented copies. "
                    "Rebuild all affected files with --source-only to confirm.\n", clean);
    break;
  }
  tmt_header_contexts_free(contexts, count);
}

/* One source compiled into several objects yields several copies of each mutant: keep exactly one
   per source mutant, so it is evaluated, check-pointed and reported once. */
static int collapse_build_copies(tmt_mutant_list *mutants, const trace_summary *base_ts,
                                 bool reach_trusted, bool verify_unreached, bool is_source_only,
                                 bool quiet, tmt_stats *stats) {
  if (mutants->count < 2) return 0;
  size_t *order = sorted_copy_indices(mutants);
  bool *dropped = (bool *)calloc(mutants->count, sizeof(bool));
  if (!order || !dropped) { free(order); free(dropped); return -1; }
  size_t rebuilds = 0, skipped_margins = 0;
  for (size_t begin = 0; begin < mutants->count; ) {
    size_t end = copy_group_end(mutants, order, begin);
    size_t n = end - begin;
    if (n > 1) {
      bool force_source = false;
      size_t pick = pick_copy_to_evaluate(mutants, order + begin, n, base_ts, reach_trusted,
                                          verify_unreached, is_source_only, &force_source);
      for (size_t k = 0; k < n; k++) dropped[order[begin + k]] = (k != pick);
      tmt_mutant *kept = &mutants->items[order[begin + pick]];
      kept->build_copies = (uint32_t)n;
      if (force_source) {
        require_source_copy(kept);
        if (kept->rule == TMT_RULE_CMP_MARGIN) skipped_margins++;
        else rebuilds++;
      }
      stats->merged_build_copies += (uint32_t)(n - 1);
    }
    begin = end;
  }
  if (skipped_margins && !quiet) {
    fprintf(stderr, "[tmtc] %zu comparison-margin mutant(s) not evaluated across copies and excluded from the score. "
                    MARGIN_RECHECK "\n", skipped_margins);
  }
  if (rebuilds && !quiet) {
    const char *reason = verify_unreached ? "--verify-unreached requires checking all copies" :
                         !reach_trusted ? "baseline reachability is uncertain" :
                         "baseline reached multiple copies";
    fprintf(stderr, "[tmtc] source replay required for %zu mutant(s) because %s. A probe changes only one copy. "
                    "If compile flags are interchangeable, compile the source once with $CC -c and link the same object into each binary.\n",
            rebuilds, reason);
  }
  remove_dropped_mutants(mutants, dropped);
  free(order);
  free(dropped);
  return 0;
}

/* Order mutants by file, span, rule and replacement (copies keep their relative order) */
static void sort_mutants_by_source_position(tmt_mutant_list *mutants) {
  if (mutants->count < 2) return;
  size_t *order = sorted_copy_indices(mutants);
  tmt_mutant *sorted = (tmt_mutant *)malloc(mutants->count * sizeof(tmt_mutant));
  if (order && sorted) {
    for (size_t i = 0; i < mutants->count; i++) sorted[i] = mutants->items[order[i]];
    memcpy(mutants->items, sorted, mutants->count * sizeof(tmt_mutant));
  }
  free(order);
  free(sorted);
}

static const tmt_mutant_list *g_id_sort_list;

static int cmp_group_by_id(const void *pa, const void *pb) {
  size_t ia = *(const size_t *)pa, ib = *(const size_t *)pb;
  int c = strcmp(g_id_sort_list->items[ia].id, g_id_sort_list->items[ib].id);
  if (c != 0) return c;
  return cmp_source_mutant_key(&g_id_sort_list->items[ia], &g_id_sort_list->items[ib]);
}

/* IDs are derived per translation unit, so across differently configured compiles of one source
   they can disagree with the source mutant they name. Make them agree before anything selects by
   ID (--candidate, --shard, checkpoint, baseline):
     - every copy of one source mutant gets the same ID (the smallest of its copies' IDs);
     - source mutants that still share an ID (the same expression in #if / #else arms) keep it for
       the first position and get a derived ID for each later one.
   Returns, per mutant, the ordinal of its source mutant in first-appearance order (the shard key),
   or NULL when the list is empty or memory ran out. */
static size_t *normalize_copy_ids(tmt_mutant_list *mutants) {
  size_t count = mutants->count;
  if (count == 0) return NULL;
  size_t *order = sorted_copy_indices(mutants);
  size_t *ordinal = (size_t *)calloc(count, sizeof(size_t));
  size_t *firsts = (size_t *)malloc(count * sizeof(size_t));   /* first member of each group */
  size_t *group_of = (size_t *)malloc(count * sizeof(size_t));
  size_t *group_begin = (size_t *)malloc((count + 1) * sizeof(size_t));
  if (!order || !ordinal || !firsts || !group_of || !group_begin) {
    free(order); free(ordinal); free(firsts); free(group_of); free(group_begin);
    return NULL;
  }

  size_t groups = 0;
  for (size_t begin = 0; begin < count; ) {
    size_t end = copy_group_end(mutants, order, begin);
    const char *min_id = mutants->items[order[begin]].id;
    for (size_t k = begin + 1; k < end; k++) {
      if (strcmp(mutants->items[order[k]].id, min_id) < 0) min_id = mutants->items[order[k]].id;
    }
    char canonical[sizeof(mutants->items[0].id)];
    snprintf(canonical, sizeof(canonical), "%s", min_id);
    for (size_t k = begin; k < end; k++) {
      memcpy(mutants->items[order[k]].id, canonical, sizeof(canonical));
      group_of[order[k]] = groups;
    }
    /* order[] breaks ties by index, so the group's first entry is its earliest mutant */
    firsts[groups] = order[begin];
    group_begin[groups] = begin;
    groups++;
    begin = end;
  }
  group_begin[groups] = count;

  /* Shard key: groups numbered by where they first appear */
  for (size_t g = 0; g < groups; g++) ordinal[firsts[g]] = 1;
  size_t next = 0;
  for (size_t i = 0; i < count; i++) {
    if (ordinal[i]) ordinal[i] = next++;
  }

  /* Distinct source mutants sharing an ID: derive a new ID for all but the first position */
  size_t *by_id = (size_t *)malloc(groups * sizeof(size_t));
  if (!by_id) {
    free(order); free(ordinal); free(firsts); free(group_of); free(group_begin);
    return NULL;
  }
  {
    memcpy(by_id, firsts, groups * sizeof(size_t));
    g_id_sort_list = mutants;
    qsort(by_id, groups, sizeof(size_t), cmp_group_by_id);
    g_id_sort_list = NULL;
    for (size_t a = 0; a < groups; ) {
      size_t b = a + 1;
      while (b < groups && strcmp(mutants->items[by_id[a]].id, mutants->items[by_id[b]].id) == 0) b++;
      for (size_t k = a + 1; k < b; k++) {
        char seed[64], hex[65];
        int sn = snprintf(seed, sizeof(seed), "%s#position%zu", mutants->items[by_id[a]].id, k - a);
        tmt_sha256_hex((const uint8_t *)seed, (size_t)sn, hex);
        hex[16] = '\0';
        size_t g = group_of[by_id[k]];
        for (size_t j = group_begin[g]; j < group_begin[g + 1]; j++) {
          memcpy(mutants->items[order[j]].id, hex, 17);
        }
      }
      a = b;
    }
    free(by_id);
  }

  /* A group's first mutant already holds the group's ordinal; hand it to the other copies */
  for (size_t i = 0; i < count; i++) ordinal[i] = ordinal[firsts[group_of[i]]];
  free(order);
  free(firsts);
  free(group_of);
  free(group_begin);
  return ordinal;
}

static int cmp_site_position(const void *pa, const void *pb) {
  const tmt_site *a = *(const tmt_site *const *)pa, *b = *(const tmt_site *const *)pb;
  int c = strcmp(a->file, b->file);
  if (c != 0) return c;
  if (a->start_off != b->start_off) return a->start_off < b->start_off ? -1 : 1;
  if (a->end_off != b->end_off) return a->end_off < b->end_off ? -1 : 1;
  if (a->rule != b->rule) return a->rule < b->rule ? -1 : 1;
  return 0;
}

/* Sites counted once per source position, however many objects the source was compiled into */
static uint32_t count_unique_sites(const tmt_site_list *sites) {
  if (sites->count < 2) return (uint32_t)sites->count;
  const tmt_site **sorted = (const tmt_site **)malloc(sites->count * sizeof(*sorted));
  if (!sorted) return (uint32_t)sites->count;
  for (size_t i = 0; i < sites->count; i++) sorted[i] = &sites->items[i];
  qsort(sorted, sites->count, sizeof(*sorted), cmp_site_position);
  uint32_t unique = 1;
  for (size_t i = 1; i < sites->count; i++) {
    if (cmp_site_position(&sorted[i - 1], &sorted[i]) != 0) unique++;
  }
  free(sorted);
  return unique;
}

static int run_analyze(const tmt_config *cfg_in, tmt_mutant_list *mutants, tmt_stats *stats, bool owns_tree_lock, int *checkpoint_lock, char **prior_report);
static int run_analyze_locked(const tmt_config *cfg_in, tmt_mutant_list *mutants, tmt_stats *stats, bool owns_tree_lock);

typedef struct {
  unsigned long long dev, ino;
  long long size, sec;
  long nsec;
  bool keep, stale;
  unsigned long long dir_dev, dir_ino; /* its directory */
  char link; /* what a link did to the program at path (begin_link in tmt_cc.c): R, B, C or F */
  const char *path;
} out_entry;

static bool parse_output_record(char *line, out_entry *e);

static bool entry_is(const out_entry *entry, const struct stat *st) {
  return S_ISREG(st->st_mode) && (unsigned long long)st->st_dev == entry->dev &&
         (unsigned long long)st->st_ino == entry->ino && (long long)st->st_size == entry->size &&
         (long long)TMT_STAT_MTIME(*st).tv_sec == entry->sec && (long)TMT_STAT_MTIME(*st).tv_nsec == entry->nsec;
}

static bool logged_output_matches(const out_entry *entry) {
  struct stat st;
  return lstat(entry->path, &st) == 0 && entry_is(entry, &st);
}

/* How many outputs of the log (left as it is) still stand as the build wrote them; *changed is the first
   that does not, in a buffer of its own */
static size_t count_standing_outputs(const char *log, const char **changed) {
  static char first[PATH_MAX];
  size_t standing = 0;
  char *copy = log ? strdup(log) : NULL;
  for (char *line = copy, *nl; line && (nl = strchr(line, '\n')) != NULL; line = nl + 1) {
    *nl = '\0';
    out_entry e;
    if (!parse_output_record(line, &e) || e.link || e.stale) continue;
    if (logged_output_matches(&e)) {
      standing++;
    } else if (changed && !*changed) {
      snprintf(first, sizeof(first), "%s", e.path);
      *changed = first;
    }
  }
  free(copy);
  return standing;
}

/* Up to five names of a list, relative to the project, for a message */
static void name_some(const char *abs_proj, const out_entry *const *items, size_t n, char *out, size_t cap) {
  size_t plen = strlen(abs_proj);
  out[0] = '\0';
  for (size_t i = 0; i < n && i < 5; i++) {
    size_t used = strlen(out);
    snprintf(out + used, cap - used, "%s%s", i ? ", " : "", items[i]->path + plen + 1);
  }
  if (n > 5) {
    size_t used = strlen(out);
    snprintf(out + used, cap - used, ", ...");
  }
}

/* Where --restore-outputs keeps the program that stood at path before the build linked over it */
static void saved_output_path(const char *log_path, const char *path, char out[1200]) {
  char key[65];
  tmt_sha256_hex((const uint8_t *)path, strlen(path), key);
  snprintf(out, 1200, "%s.saved/%s", log_path, key);
}

static void report_aside(const char *path, const char *aside, const char *why) {
  char clean[PATH_MAX], name[PATH_MAX], full[2 * PATH_MAX];
  snprintf(full, sizeof(full), "%.*s%s", aside[0] == '/' ? 0 : (int)(strrchr(path, '/') + 1 - path), path, aside);
  tmt_sanitize_terminal(path, clean, sizeof(clean));
  tmt_sanitize_terminal(full, name, sizeof(name));
  fprintf(stderr, "targeted-mutation-c: warning: the file that stood at %s is kept as %s (%s)\n", clean, name, why);
}

static bool no_room(int why) { return why == ENOSPC || why == EDQUOT; }

/* Rename in a directory, never over another file */
static int rename_new(int dirfd, const char *from, const char *to) {
#ifdef __APPLE__
  return renameatx_np(dirfd, from, dirfd, to, RENAME_EXCL);
#elif defined(SYS_renameat2)
  return (int)syscall(SYS_renameat2, dirfd, from, dirfd, to, 1u /* RENAME_NOREPLACE */);
#else
  (void)dirfd; (void)from; (void)to;
  errno = ENOSYS;
  return -1;
#endif
}

/* Deletes an aside, and the directory that was made for it, if any */
static bool remove_aside(int dirfd, char *aside) {
  if (unlinkat(dirfd, aside, 0) != 0) return false;
  char *slash = strchr(aside, '/');
  if (slash) {
    *slash = '\0';
    (void)unlinkat(dirfd, aside, AT_REMOVEDIR);
  }
  return true;
}

/* Move the file *st describes to a name of its own beside it, aside. The name may have gone to
   another file since the look: that one goes back, or is kept aside and reported when yet another
   one stands there by then. Nothing is deleted or written over, and no inode is needed: the disk may
   be out of them. 1: moved, 0: it was another file, 2: nothing is there any more, -1: errno */
static int take_aside(int dirfd, const char *path, const struct stat *st, char aside[PATH_MAX]) {
  const char *name = strrchr(path, '/') + 1;
  struct stat moved;
  int done = -1;
  for (int n = 0; n < 10000 && done != 0; n++) {
    snprintf(aside, PATH_MAX, ".tmtc-aside-%ld-%d", (long)getpid(), n);
    done = rename_new(dirfd, name, aside);
    if (done == 0 || errno == EEXIST) continue;
    if (errno == ENOENT) return 2;
    if (errno != ENOSYS && errno != EINVAL && errno != ENOTSUP && errno != EPERM) return -1;
    /* Not on this filesystem: a new directory is ours alone as well */
    if (mkdirat(dirfd, aside, 0700) != 0) {
      if (errno == EEXIST) continue;
      return -1;
    }
    size_t len = strlen(aside);
    snprintf(aside + len, PATH_MAX - len, "/%s", name);
    done = renameat(dirfd, name, dirfd, aside);
    if (done != 0) {
      int why = errno;
      aside[len] = '\0';
      (void)unlinkat(dirfd, aside, AT_REMOVEDIR);
      errno = why;
      return why == ENOENT ? 2 : -1;
    }
  }
  if (done != 0) return -1;
  if (fstatat(dirfd, aside, &moved, AT_SYMLINK_NOFOLLOW) == 0 && moved.st_dev == st->st_dev &&
      moved.st_ino == st->st_ino && moved.st_size == st->st_size &&
      TMT_STAT_MTIME(moved).tv_sec == TMT_STAT_MTIME(*st).tv_sec &&
      TMT_STAT_MTIME(moved).tv_nsec == TMT_STAT_MTIME(*st).tv_nsec) {
    return 1;
  }
  /* Perhaps a directory, which cannot be linked */
  if (rename_new(dirfd, aside, name) == 0) {
    char *slash = strchr(aside, '/');
    if (slash) *slash = '\0';
    if (slash) (void)unlinkat(dirfd, aside, AT_REMOVEDIR);
  } else if (linkat(dirfd, aside, dirfd, name, 0) == 0) {
    (void)remove_aside(dirfd, aside);
  } else {
    char why[160];
    snprintf(why, sizeof(why), "it was written just then, and cannot go back: %s", strerror(errno));
    report_aside(path, aside, why);
  }
  return 0;
}

/* What became of each program of the project a link wrote over */
typedef struct {
  out_entry original; /* as it was before the first link */
  out_entry last;     /* the last thing a link logged about it */
  out_entry remains;  /* what the last failed link left, when link is F */
  out_entry output;   /* the last instrumented output recorded at its path, */
  bool instrumented;  /* if any */
  out_entry doubtful; /* what stood there when a link began, and the one before it had logged no end:
                         perhaps its output, perhaps another program */
} replaced_output;

/* Copy the saved program beside its place, and give it its name unless there is one of that name */
static bool put_back(const char *saved, int dirfd, const char *name) {
  char temp[64];
  snprintf(temp, sizeof(temp), ".tmtc-restore-%ld", (long)getpid());
  if (tmt_copy_file(AT_FDCWD, saved, dirfd, temp) != 0) return false;
  if (rename_new(dirfd, temp, name) == 0) return true;
  bool ok = errno != EEXIST && linkat(dirfd, temp, dirfd, name, 0) == 0;
  int why = errno;
  (void)unlinkat(dirfd, temp, 0);
  errno = why;
  return ok;
}

static void report_deleted(const char *path) {
  char clean[PATH_MAX];
  tmt_sanitize_terminal(path, clean, sizeof(clean));
  fprintf(stderr, "targeted-mutation-c: warning: the content of the file that stood at %s is lost, which a link that did not finish "
                  "may have left: there is no room to keep it and the program it replaced\n", clean);
}

/* Whether the open file is the one *st describes, unchanged, with this name and no other */
static bool holds_that_name(int fd, int dirfd, const char *name, const struct stat *st) {
  struct stat now, named;
  return fstat(fd, &now) == 0 && fstatat(dirfd, name, &named, AT_SYMLINK_NOFOLLOW) == 0 && now.st_nlink == 1 &&
         now.st_dev == named.st_dev && now.st_ino == named.st_ino && now.st_dev == st->st_dev && now.st_ino == st->st_ino &&
         now.st_size == st->st_size && TMT_STAT_MTIME(now).tv_sec == TMT_STAT_MTIME(*st).tv_sec &&
         TMT_STAT_MTIME(now).tv_nsec == TMT_STAT_MTIME(*st).tv_nsec;
}

/* Without room for so much as another name, the saved program goes into the very file *st describes, once
   what that one held is at elsewhere, or gone if there is no room there either. It is open: whatever
   takes its name meanwhile is not touched. 1: done, 0: another file has the name, -1: errno */
static int write_in_place(const char *saved, int dirfd, const char *path, const struct stat *st, const char *elsewhere) {
  const char *name = strrchr(path, '/') + 1;
  int in = open(saved, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  int fd = in >= 0 ? openat(dirfd, name, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : -1;
  int done = -1, why = errno;
  if (fd >= 0 && !holds_that_name(fd, dirfd, name, st)) {
    done = 0;
  } else if (fd >= 0) {
    bool there = tmt_copy_open_file(fd, AT_FDCWD, elsewhere) == 0;
    why = errno;
    if (there || no_room(why)) {
      /* Another program may have written it, or given it another name, during the copy */
      if (!holds_that_name(fd, dirfd, name, st)) {
        done = 0;
      } else if (ftruncate(fd, 0) == 0) {
        if (there) report_aside(path, elsewhere, "a link that did not finish may have left it, or another program written it");
        else report_deleted(path);
        there = false;
        done = lseek(fd, 0, SEEK_SET) == 0 && tmt_copy_into(in, fd) == 0 && fsync(fd) == 0 ? 1 : -1;
        why = errno;
        struct stat now, named;
        if (done == 1 && (fstat(fd, &now) != 0 || fstatat(dirfd, name, &named, AT_SYMLINK_NOFOLLOW) != 0 ||
                          now.st_dev != named.st_dev || now.st_ino != named.st_ino)) {
          done = -1; /* its name went to another one: the copy stays */
          why = ESTALE;
        }
      } else {
        why = errno;
      }
      if (there) (void)unlink(elsewhere);
    }
  }
  if (fd >= 0 && close(fd) != 0 && done == 1) {
    done = -1;
    why = errno;
  }
  if (in >= 0) close(in);
  errno = why;
  return done;
}

/* Put a replaced program back with its mode and times: no newer than it was, so the next build
   still sees what is out of date. What stands there gives way only if it can be the remains of a
   link: the very file seen after a failed one, or any after one that was cut. It is moved aside, not
   deleted: another program may have written it just then. Written beside its place, then linked to its name,
   never over a file something else put there. The path was resolved when it was saved: when its
   directory is another one by now, a link, or gone, nothing is written and the copy is kept */
static bool restore_output(const char *log_path, const char *path, const replaced_output *r, bool cut) {
  /* Nothing logged after its start. The mark of a link that runs (begin_link in tmt_cc.c) is there
     still when the link was stopped. Without it, its end could not be logged, and what stands there may
     have been written since */
  char saved[1200], dir[PATH_MAX], real_dir[PATH_MAX], aside[PATH_MAX] = "", elsewhere[1300];
  saved_output_path(log_path, path, saved);
  snprintf(elsewhere, sizeof(elsewhere), "%s.linking", saved);
  bool stopped = access(elsewhere, F_OK) == 0;
  struct stat st;
  if (lstat(saved, &st) != 0) return false;
  const char *name = strrchr(path, '/') + 1;
  snprintf(dir, sizeof(dir), "%.*s", name - path > 1 ? (int)(name - path - 1) : 1, path);
  int dirfd = open(dir, OPEN_DIR_FLAGS);
  bool ok = dirfd >= 0 && realpath(dir, real_dir) != NULL;
  if (ok && (strcmp(dir, real_dir) != 0 || fstat(dirfd, &st) != 0 || (unsigned long long)st.st_dev != r->original.dir_dev ||
             (unsigned long long)st.st_ino != r->original.dir_ino)) {
    ok = false;
    errno = ESTALE; /* another directory took its place */
  }
  if (ok && fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && r->instrumented && entry_is(&r->output, &st)) {
    ok = false;
    errno = EEXIST; /* the instrumented output could not be removed: nobody wrote another one */
  }
  if (ok && fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
      ((cut && !stopped) || (r->doubtful.link && entry_is(&r->doubtful, &st)))) {
    ok = false;
    errno = EEXIST; /* whose file this is, is not known */
  }
  if (ok && r->instrumented && tmt_file_holds_instrumented_code(path)) {
    ok = false;
    errno = EEXIST; /* instrumented still, whatever rewrote it: not what the user would keep */
  }
  if (ok && fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
    if (!S_ISREG(st.st_mode) || !(cut || (r->remains.link == 'F' && entry_is(&r->remains, &st)))) {
      unlink(saved); /* something wrote it after the build: that one counts */
      close(dirfd);
      return false;
    }
    int moved = take_aside(dirfd, path, &st, aside);
    if (moved < 0 && no_room(errno)) {
      snprintf(elsewhere, sizeof(elsewhere), "%s.replaced", saved);
      moved = write_in_place(saved, dirfd, path, &st, elsewhere);
      if (moved == 1) {
        unlink(saved);
        close(dirfd);
        return true;
      }
      if (moved == 0) { /* changed, or with other names: neither it nor the copy is given up */
        moved = -1;
        errno = EBUSY;
      }
    }
    if (moved == 0) {
      unlink(saved); /* another one took the name just now: it counts as well */
      close(dirfd);
      return false;
    }
    ok = moved > 0;
    if (moved != 1) aside[0] = '\0';
  }
  bool copied = ok && put_back(saved, dirfd, name);
  snprintf(elsewhere, sizeof(elsewhere), "%s.replaced", saved);
  if (ok && !copied && aside[0] && no_room(errno)) {
    /* A half written program may hold the very room the saved one needs: it goes to where that one is,
       or away when there is none there either */
    int why = errno;
    bool there = tmt_copy_file(dirfd, aside, AT_FDCWD, elsewhere) == 0;
    bool full = !there && no_room(errno);
    errno = why;
    if ((there || full) && remove_aside(dirfd, aside)) {
      snprintf(aside, sizeof(aside), "%s", there ? elsewhere : "");
      if (!there) report_deleted(path);
      copied = put_back(saved, dirfd, name);
    } else if (there) {
      (void)unlink(elsewhere);
    }
  }
  int failed = errno;
  if (aside[0]) report_aside(path, aside, "a link that did not finish may have left it, or another program written it");
  errno = failed;
  ok = copied;
  int why = errno;
  if (dirfd >= 0) close(dirfd);
  if (ok) {
    unlink(saved);
    return true;
  }
  char clean[PATH_MAX];
  tmt_sanitize_terminal(path, clean, sizeof(clean));
  fprintf(stderr, "targeted-mutation-c: warning: could not put %s back (%s); it is kept as %s\n", clean,
          strerror(why), saved);
  return false;
}

/* One line of the log of outputs (append_outputs_log in tmt_cc.c), which it changes: e points into
   it. False for the rest of a record that was cut short: those lack the mark at the end */
static bool parse_output_record(char *line, out_entry *e) {
  size_t len = strlen(line);
  int off = 0, more = 0;
  memset(e, 0, sizeof(*e));
  if (len < 2 || strcmp(line + len - 2, "\t.") != 0) return false;
  line[len - 2] = '\0';
  if (sscanf(line, "%llu\t%llu\t%lld\t%lld\t%ld\t%n", &e->dev, &e->ino, &e->size, &e->sec, &e->nsec, &off) != 5 ||
      off <= 0) return false;
  char *at = line + off;
  if (!at[0] || at[1] != '\t') return false;
  if (at[0] == 'K') e->keep = true;
  else if (at[0] == 'S') e->stale = true;
  else if (strchr("RBCF", at[0])) e->link = at[0];
  else if (at[0] != 'O') return false;
  at += 2;
  if (sscanf(at, "%llu\t%llu\t%n", &e->dir_dev, &e->dir_ino, &more) != 2 || more <= 0) return false;
  at += more;
  e->path = at;
  return at[0] == '/';
}

/* Pointers into *buf, both freed by the caller */
static replaced_output *replaced_outputs(const char *log_path, const char *abs_proj, char **buf, size_t *n) {
  size_t len = 0, cap = 0, plen = strlen(abs_proj);
  replaced_output *items = NULL;
  *n = 0;
  *buf = log_path[0] ? tmt_read_file(log_path, &len) : NULL;
  if (!*buf) return NULL;
  for (char *line = *buf, *nl; (nl = strchr(line, '\n')) != NULL; line = nl + 1) {
    *nl = '\0';
    out_entry e;
    if (!parse_output_record(line, &e) || e.keep || e.stale) continue;
    if (strncmp(e.path, abs_proj, plen) != 0 || e.path[plen] != '/') continue;
    size_t i = 0;
    while (i < *n && strcmp(items[i].original.path, e.path) != 0) i++;
    if (i == *n) {
      if (e.link != 'R') continue;
      if (*n == cap) {
        size_t ncap = cap ? cap * 2 : 8;
        replaced_output *grown = (replaced_output *)realloc(items, ncap * sizeof(*grown));
        if (!grown) break;
        items = grown;
        cap = ncap;
      }
      memset(&items[*n], 0, sizeof(items[*n]));
      items[(*n)++].original = e;
    }
    if (e.link == 'F') items[i].remains = e;
    if (e.link) {
      bool begins = e.link == 'R' || e.link == 'B';
      if (begins && (items[i].last.link == 'R' || items[i].last.link == 'B')) items[i].doubtful = e;
      items[i].last = e;
    } else {
      items[i].instrumented = true;
      items[i].output = e;
    }
  }
  return items;
}

/* Said before the tests run: whatever else uses these programs gets the instrumented ones */
static void note_replaced_outputs(const tmt_config *cfg, const char *abs_proj) {
  size_t n = 0, shown = 0;
  char *buf = NULL;
  replaced_output *items = replaced_outputs(cfg->outputs_log, abs_proj, &buf, &n);
  const out_entry *ptrs[5];
  for (size_t i = 0; i < n; i++) {
    if (!items[i].instrumented) continue; /* a program of plain sources was linked there */
    if (shown < 5) ptrs[shown] = &items[i].original;
    shown++;
  }
  if (shown > 0) {
    char names[1024];
    name_some(abs_proj, ptrs, shown, names, sizeof(names));
    fprintf(stderr,
            "[tmtc] note: the instrumented build replaced %zu existing program%s (%s). Do not use %s for anything "
            "else during this run. At the end %s %s\n",
            shown, shown == 1 ? "" : "s", names, shown == 1 ? "it" : "them", shown == 1 ? "it is" : "they are",
            cfg->keep_instrumented_outputs ? "left instrumented (--keep-instrumented-outputs)"
            : cfg->restore_outputs         ? "restored (--restore-outputs)"
                                           : "removed (--restore-outputs puts back the replaced files)");
  }
  free(items);
  free(buf);
}

/* After the instrumented outputs are removed: the replaced programs whose place is free, or holds
   only what a failed or interrupted link left. One the build or the tests have written since is
   left alone */
static void restore_replaced_outputs(const tmt_config *cfg, const char *abs_proj) {
  size_t n = 0, restored = 0;
  char *buf = NULL;
  replaced_output *items = replaced_outputs(cfg->outputs_log, abs_proj, &buf, &n);
  for (size_t i = 0; i < n; i++) {
    const replaced_output *r = &items[i];
    char link = r->last.link;
    if (logged_output_matches(&r->original)) {
      char saved[1200]; /* never touched */
      saved_output_path(cfg->outputs_log, r->original.path, saved);
      unlink(saved);
      continue;
    }
    /* Nothing logged after its start: stopped with the linker. A file still as it was then is not
       the link's */
    bool cut = (link == 'R' || link == 'B') && !logged_output_matches(&r->last);
    restored += restore_output(cfg->outputs_log, r->original.path, r, cut);
  }
  if (restored > 0 && !cfg->quiet) {
    fprintf(stderr, "targeted-mutation-c: restored %zu program%s the instrumented build had replaced "
                    "(--restore-outputs)\n", restored, restored == 1 ? "" : "s");
  }
  free(items);
  free(buf);
}

/* The outputs tmt-cc wrote into the project (TMT_OUTPUTS_LOG) are instrumented: a later plain build
   would not remake them (they are newer than their sources) and a test run on them measures the
   instrumented code. Each one nothing has rewritten since (same file, size and time) is removed,
   unless the run keeps them; either way the user is told. */
static size_t settle_instrumented_outputs(const tmt_config *cfg, const char *log_path, bool stale_only, bool owns_tree_lock) {
  size_t len = 0;
  char *buf = tmt_read_file(log_path, &len);
  char abs_proj[PATH_MAX];
  if (!buf || !realpath(cfg->project_dir, abs_proj)) {
    free(buf);
    return 0;
  }
  size_t plen = strlen(abs_proj);
  size_t n = 0, cap = 0;
  out_entry *entries = NULL;
  bool has_stale = false;
  for (char *line = buf, *nl; line && *line; line = nl ? nl + 1 : NULL) {
    nl = strchr(line, '\n');
    if (!nl) break; /* a line still being written */
    *nl = '\0';
    out_entry e;
    if (!parse_output_record(line, &e) || e.link) continue;
    if (n == cap) {
      size_t ncap = cap ? cap * 2 : 32;
      out_entry *grown = (out_entry *)realloc(entries, ncap * sizeof(*grown));
      if (!grown) break;
      entries = grown;
      cap = ncap;
    }
    entries[n++] = e;
    has_stale |= e.stale;
  }
  if (stale_only && !has_stale) {
    free(entries);
    free(buf);
    return 0;
  }
  const out_entry **removed = (const out_entry **)calloc(n ? n : 1, sizeof(*removed));
  const out_entry **kept = (const out_entry **)calloc(n ? n : 1, sizeof(*kept));
  const out_entry **gone = (const out_entry **)calloc(n ? n : 1, sizeof(*gone));
  size_t nremoved = 0, nkept = 0, ngone = 0;
  for (size_t i = 0; removed && kept && gone && i < n; i++) {
    out_entry *e = &entries[i];
    bool later = false; /* the last record of a path is the one that counts */
    for (size_t j = i + 1; j < n && !later; j++) later = strcmp(entries[j].path, e->path) == 0;
    if (later || (stale_only && !e->stale) ||
        strncmp(e->path, abs_proj, plen) != 0 || e->path[plen] != '/') continue;
    /* The path was logged resolved: a directory on it that has become a link since (build/ moved
       away and linked back) would take the removal elsewhere */
    {
      char dir[PATH_MAX], real_dir[PATH_MAX];
      const char *slash = strrchr(e->path, '/');
      size_t dlen = (size_t)(slash - e->path);
      if (dlen == 0 || dlen >= sizeof(dir)) continue;
      memcpy(dir, e->path, dlen);
      dir[dlen] = '\0';
      if (!realpath(dir, real_dir)) {
        if (errno == ENOENT && !e->stale) gone[ngone++] = e; /* its directory was moved (mv build release) */
        continue;
      }
      if (strcmp(real_dir, dir) != 0) continue;
    }
    struct stat st;
    if (lstat(e->path, &st) != 0 && errno == ENOENT) {
      if (!e->stale) gone[ngone++] = e; /* removed, or renamed (built as app.tmp, then moved to app) */
      continue;
    }
    if (!logged_output_matches(e)) {
      /* Rewritten after the link. strip or codesign leave it as instrumented as it was: still this
         run's output. Anything else that stands there is someone's own */
      char saved[1200];
      if (!cfg->restore_outputs || e->stale || e->keep) continue;
      saved_output_path(log_path, e->path, saved); /* only where the user's own program waits to go back */
      if (access(saved, F_OK) != 0 || lstat(e->path, &st) != 0 || !S_ISREG(st.st_mode) ||
          !tmt_file_holds_instrumented_code(e->path)) continue;
      e->dev = (unsigned long long)st.st_dev;
      e->ino = (unsigned long long)st.st_ino;
      e->size = (long long)st.st_size;
      e->sec = (long long)TMT_STAT_MTIME(st).tv_sec;
      e->nsec = (long)TMT_STAT_MTIME(st).tv_nsec;
    }
    int gone_now = -1;
    if (!cfg->keep_instrumented_outputs && !e->keep && (!e->stale || owns_tree_lock)) {
      char dir[PATH_MAX];
      const char *name = strrchr(e->path, '/') + 1;
      snprintf(dir, sizeof(dir), "%.*s", (int)(name - e->path - 1), e->path);
      int dirfd = open(dir, OPEN_DIR_FLAGS);
      bool same_dir = dirfd >= 0 && fstat(dirfd, &st) == 0 && (unsigned long long)st.st_dev == e->dir_dev &&
                      (unsigned long long)st.st_ino == e->dir_ino;
      if (same_dir && fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        char aside[PATH_MAX];
        gone_now = entry_is(e, &st) ? take_aside(dirfd, e->path, &st, aside) : 0;
        if (gone_now < 0 && no_room(errno)) {
          /* Not even for another name. It was to be deleted: so it is, if it is this one still */
          gone_now = fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !entry_is(e, &st) ? 0
                     : unlinkat(dirfd, name, 0) == 0 ? 3 : -1;
        }
        if (gone_now == 1) {
          if (!remove_aside(dirfd, aside)) {
            report_aside(e->path, aside, "an instrumented output, which could not be deleted");
            gone_now = 0;
          }
        } else if (gone_now == 2) {
          gone_now = 0;
        }
      }
      if (dirfd >= 0) close(dirfd);
    }
    if (gone_now > 0) {
      removed[nremoved++] = e;
    } else if (gone_now < 0) {
      kept[nkept++] = e;
    }
  }
  char names[1024];
  if (stale_only && nremoved > 0 && !cfg->quiet) {
    name_some(abs_proj, removed, nremoved, names, sizeof(names));
    fprintf(stderr, "[tmtc] removed %zu stale instrumented object(s) (%s); retrying the build once\n",
            nremoved, names);
  }
  if (!stale_only && nremoved > 0 && !cfg->quiet) {
    name_some(abs_proj, removed, nremoved, names, sizeof(names));
    fprintf(stderr,
            "targeted-mutation-c: removed %zu instrumented build output%s from the project (%s); the next build "
            "makes %s again from the sources. --keep-instrumented-outputs keeps them\n",
            nremoved, nremoved == 1 ? "" : "s", names, nremoved == 1 ? "it" : "them");
  }
  if (!stale_only && nkept > 0) {
    name_some(abs_proj, kept, nkept, names, sizeof(names));
    fprintf(stderr,
            "targeted-mutation-c: note: %zu build output%s in the project %s still instrumented (%s); rebuild "
            "before using %s for anything else\n",
            nkept, nkept == 1 ? "" : "s", nkept == 1 ? "is" : "are", names, nkept == 1 ? "it" : "them");
  }
  if (!stale_only && ngone > 0 && !cfg->quiet) {
    name_some(abs_proj, gone, ngone, names, sizeof(names));
    fprintf(stderr,
            "targeted-mutation-c: note: %zu instrumented build output%s %s no longer where the build wrote %s (%s); "
            "if the build renamed %s, the new name%s still hold%s instrumented code: rebuild before using %s\n",
            ngone, ngone == 1 ? "" : "s", ngone == 1 ? "is" : "are", ngone == 1 ? "it" : "them", names,
            ngone == 1 ? "it" : "them", ngone == 1 ? "" : "s", ngone == 1 ? "s" : "", ngone == 1 ? "it" : "them");
  }
  free(removed);
  free(kept);
  free(gone);
  free(entries);
  free(buf);
  if (!stale_only && cfg->restore_outputs) restore_replaced_outputs(cfg, abs_proj);
  return nremoved;
}

/* One analyze at a time in a project: two runs in one tree rebuild the same outputs and run the
   same programs, so each spoils the other's traces (every mutant incomplete). The lock is a file
   in /tmp named by the user and the project's real path, so runs with other TMPDIRs meet too. The
   run that holds it removes it at the end, still holding it; a run that opened the file before
   that and gets the lock afterwards finds the path no longer names its file and opens it again,
   so two runs never both hold "the" lock. Returns the descriptor for release_tree_lock, -1 when
   another run holds it (*holder: its pid, 0 when unknown), or -2 when no lock could be made (the
   project run goes on). A NULL holder selects a separate checkpoint lock, which is mandatory. */
static char g_tree_lock_path[128], g_checkpoint_lock_path[128];

static int take_tree_lock(const char *name, long *holder, char held_path[128]) {
  bool checkpoint = holder == NULL;
  if (holder) *holder = 0;
  char real[PATH_MAX];
  if (!realpath(name, real) && (!checkpoint || !resolve_output(name, real))) return -2;
  char hex[65];
  tmt_sha256_hex((const uint8_t *)real, strlen(real), hex);
  char path[128];
  snprintf(path, sizeof(path), "/tmp/tmt-c-lock-%s%lu-%.16s", checkpoint ? "checkpoint-" : "", (unsigned long)getuid(), hex);
  for (int attempt = 0; attempt < 8; attempt++) {
    /* Close-on-exec: a build's daemon that outlives the run must not keep holding it */
    int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -2;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid()) {
      close(fd);
      return -2;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
      int err = errno;
      char buf[32] = "";
      ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
      if (n > 0) {
        buf[n] = '\0';
        if (holder) *holder = strtol(buf, NULL, 10);
      }
      close(fd);
      return err == EWOULDBLOCK || err == EAGAIN ? -1 : -2;
    }
    /* The run before removed it between our open and our lock: take the new one */
    struct stat now;
    if (stat(path, &now) != 0 || now.st_dev != st.st_dev || now.st_ino != st.st_ino) {
      close(fd);
      continue;
    }
    char pid[32];
    int pl = snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
    if (ftruncate(fd, 0) == 0 && pl > 0) (void)!pwrite(fd, pid, (size_t)pl, 0);
    snprintf(held_path, 128, "%s", path);
    return fd;
  }
  return -2;
}

/* Removes the lock file (only if the path still names it) while holding it, then lets it go */
static void release_tree_lock(int fd, char held_path[128]) {
  if (fd < 0) return;
  struct stat held, now;
  if (held_path[0] && fstat(fd, &held) == 0 && lstat(held_path, &now) == 0 &&
      held.st_dev == now.st_dev && held.st_ino == now.st_ino) {
    (void)unlink(held_path);
  }
  held_path[0] = '\0';
  close(fd);
}

int tmt_run_analyze(const tmt_config *cfg_in, tmt_mutant_list *mutants, tmt_stats *stats) {
  int lock_fd = -2;
  /* --report-only too: it builds and tests in the tree as well */
  if (!cfg_in->allow_concurrent_runs) {
    long holder = 0;
    lock_fd = take_tree_lock(cfg_in->project_dir, &holder, g_tree_lock_path);
    if (lock_fd == -1) {
      memset(stats, 0, sizeof(*stats));
      char clean[600];
      tmt_sanitize_terminal(cfg_in->project_dir, clean, sizeof(clean));
      stats->baseline_failed = true;
      if (holder > 0) {
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "another tmtc analyze (pid %ld) is running in %s: two runs in one tree rebuild the same outputs "
                 "and spoil each other's traces; run them one after the other, or each in a worktree of its own "
                 "(--allow-concurrent-runs when their builds write different outputs)",
                 holder, clean);
      } else {
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "another tmtc analyze is running in %s: two runs in one tree rebuild the same outputs and spoil "
                 "each other's traces; run them one after the other, or each in a worktree of its own "
                 "(--allow-concurrent-runs when their builds write different outputs)", clean);
      }
      return 1;
    }
    if (lock_fd == -2 && !cfg_in->quiet) {
      fprintf(stderr, "targeted-mutation-c: warning: could not take the lock of this project in /tmp; another "
                      "analyze started in it now would not be stopped\n");
    }
  }
  int rc = run_analyze_locked(cfg_in, mutants, stats, lock_fd >= 0);
  release_tree_lock(lock_fd, g_tree_lock_path);
  return rc;
}

static int run_analyze_locked(const tmt_config *cfg_in, tmt_mutant_list *mutants, tmt_stats *stats, bool owns_tree_lock) {
  /* Large: kept off the stack; one run at a time */
  static tmt_config run_cfg;
  run_cfg = *cfg_in;
  run_cfg.outputs_log[0] = '\0';
  {
    const char *tmp_base = tmt_runner_tmp_base();
    if (!tmp_base[0]) tmp_base = "/tmp";
    /* Not inside the project: the checkpoint's digest of the project would see it */
    char real_base[PATH_MAX], real_proj[PATH_MAX];
    if (realpath(tmp_base, real_base) && realpath(run_cfg.project_dir, real_proj)) {
      size_t pl = strlen(real_proj);
      if (strncmp(real_base, real_proj, pl) == 0 && (real_base[pl] == '/' || real_base[pl] == '\0')) tmp_base = "/tmp";
    }
    int ln = snprintf(run_cfg.outputs_log, sizeof(run_cfg.outputs_log), "%s/tmt-c-outputs-XXXXXX", tmp_base);
    int fd = ln > 0 && (size_t)ln < sizeof(run_cfg.outputs_log) ? mkstemp(run_cfg.outputs_log) : -1;
    if (fd < 0 && strcmp(tmp_base, "/tmp") != 0) { /* TMPDIR full or not writable */
      snprintf(run_cfg.outputs_log, sizeof(run_cfg.outputs_log), "/tmp/tmt-c-outputs-XXXXXX");
      fd = mkstemp(run_cfg.outputs_log);
    }
    if (fd >= 0) close(fd);
    else {
      run_cfg.outputs_log[0] = '\0';
      fprintf(stderr, "targeted-mutation-c: warning: cannot create the log of build outputs in %s or /tmp (%s); "
                      "instrumented outputs the build writes are not removed at the end, so rebuild before using them\n",
              tmp_base, strerror(errno));
    }
  }
  double started = tmt_now_sec();
  int checkpoint_lock = -1;
  char *prior_report = NULL;
  int rc = run_analyze(&run_cfg, mutants, stats, owns_tree_lock, &checkpoint_lock, &prior_report);
  free(prior_report);
  release_tree_lock(checkpoint_lock, g_checkpoint_lock_path);
  if (stats->total_sec == 0) {
    /* a run that stopped early (a failed or timed-out baseline): all of it before the mutants */
    stats->total_sec = tmt_now_sec() - started;
    stats->setup_sec = stats->total_sec;
  }
  if (run_cfg.outputs_log[0]) {
    settle_instrumented_outputs(&run_cfg, run_cfg.outputs_log, false, owns_tree_lock);
    unlink(run_cfg.outputs_log);
    if (run_cfg.restore_outputs) {
      char saved[1120];
      snprintf(saved, sizeof(saved), "%s.saved", run_cfg.outputs_log);
      DIR *d = opendir(saved);
      for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        size_t len = strlen(e->d_name);
        if (len > 8 && strcmp(e->d_name + len - 8, ".linking") == 0) (void)unlinkat(dirfd(d), e->d_name, 0);
      }
      if (d) closedir(d);
      if (rmdir(saved) != 0 && errno != ENOENT) {
        fprintf(stderr, "targeted-mutation-c: warning: programs that were not put back are kept in %s\n", saved);
      }
    }
  }
  uint32_t sig_code = 0;
  if (tmt_runner_interrupted(&sig_code) && !stats->interrupted) {
    /* A signal usually makes the running command fail (a failed baseline), but a command may also
       trap it and exit 0, and the run goes on to end incomplete: either way it is an interrupted
       run (verification/tla/RunOutcome.tla) */
    stats->baseline_failed = false;
    stats->baseline_error[0] = '\0';
    stats->diagnostic_complete = false;
    stats->interrupted = true;
    stats->interrupted_code = sig_code;
    for (size_t j = 0; j < mutants->count; j++) {
      if (mutants->items[j].verdict == 0) mutants->items[j].verdict = TMT_V_UNEVALUATED;
    }
    compute_stats(mutants, stats);
    rc = (int)TmtCTypes_compute_exit_code(sig_code, false, stats->incomplete, 0, false, false);
  }
  return rc;
}

/* What the verdicts alone would pass over: a run that judged nothing, or not all it was asked for, is
   incomplete, not clean */
static void note_inconclusive(const tmt_config *cfg, const tmt_mutant_list *mutants, bool copies_fail, tmt_stats *stats) {
  char why[600] = "";
  if (stats->non_viable > 0 && stats->non_viable + stats->ignored == stats->total_mutants) {
    const tmt_mutant *first = NULL;
    for (size_t i = 0; i < mutants->count && !first; i++) {
      if (mutants->items[i].verdict == TMT_V_NON_VIABLE) first = &mutants->items[i];
    }
    snprintf(why, sizeof(why), "all %u mutants are non-viable, so the tests judged none. First: %s:%u: %s", stats->non_viable,
             first ? first->file : "?", first ? first->line : 0, first && first->detail[0] ? first->detail : "no reason recorded");
  }
  size_t missing = 0;
  for (size_t i = 0; i < cfg->candidate_count; i++) missing += !cfg->candidates[i].matched;
  uint32_t unscored = 0;
  for (size_t i = 0; cfg->candidates_selected && i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if (m->explicit_candidate && tmt_unscored_candidate(m->verdict)) unscored++;
  }
  if (missing || unscored) {
    snprintf(why, sizeof(why), "selected candidates were not judged: %zu unmatched ID(s) or prefix(es) "
             "(check targets, --lines, rules and profile), %u --candidate mutant(s) unreached, non-viable or ignored",
             missing, unscored);
    stats->incomplete += unscored;
    stats->incomplete = missing > UINT32_MAX - stats->incomplete ? UINT32_MAX : stats->incomplete + (uint32_t)missing;
    char clean[600];
    tmt_sanitize_terminal(why, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: error: %s\n", clean);
  }
  if (!why[0] && !copies_fail) return;
  if (why[0]) snprintf(stats->incomplete_reason, sizeof(stats->incomplete_reason), "%s", why);
  if (stats->incomplete == 0) stats->incomplete = 1;
}

/* What a step that ran out of time says: the limit and how to raise it (a loaded machine makes
   builds and tests slower than they are alone); empty when it did not time out */
static void time_limit_note(bool timed_out, double limit_sec, const char *option, const char *key, char *out,
                            size_t cap) {
  if (!timed_out) {
    out[0] = '\0';
    return;
  }
  double load = 0;
  long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
  char now[96] = "";
  if (getloadavg(&load, 1) == 1 && ncpu > 0) {
    snprintf(now, sizeof(now), "; the load average is %.1f on %ld CPUs now", load, ncpu);
  }
  snprintf(out, cap, "; it ran past its time limit of %g s (raise it with %s <SEC> or %s in tmt.toml; a loaded "
                     "machine runs it slower%s)", limit_sec, option, key, now);
}

/* A machine busier than its CPUs (other runs, builds): said before the baseline, whose time limit
   does not grow with the load */
static void note_machine_load(const tmt_config *cfg) {
  double load = 0;
  long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
  if (cfg->quiet || getloadavg(&load, 1) != 1 || ncpu <= 0 || load <= (double)ncpu) return;
  char limit[192];
  snprintf(limit, sizeof(limit), "--build-timeout %g%s, --baseline-timeout %g%s",
           cfg->build_timeout_sec, cfg->build_timeout_sec ? " s" : " (unlimited)",
           cfg->baseline_timeout_sec, cfg->baseline_timeout_sec ? " s" : " (unlimited)");
  fprintf(stderr, "targeted-mutation-c: note: the load average is %.1f on %ld CPUs; builds and tests run slower than alone, %s\n",
          load, ncpu, limit);
}

static void print_copy_check(const tmt_config *cfg, const char *phase) {
  if (cfg->quiet) return;
  char clean[TMT_CMD_MAX];
  const char *cc = strrchr(cfg->source_cc, '/');
  tmt_sanitize_terminal(cc ? cc + 1 : cfg->source_cc, clean, sizeof(clean));
  fprintf(stderr, "[tmtc] copy CC=%s. If objects are keyed by compiler name, prepare matching ordinary "
                  "objects for this key and flags in the private project, separate from instrumented objects.\n", clean);
  tmt_sanitize_terminal(cfg->test_cmd, clean, sizeof(clean));
  fprintf(stderr, "[tmtc] checking build copy before %s replay: test_cmd='%s' (copy: project", phase, clean);
  if (!cfg->clone_include_count && !cfg->clone_exclude_count) fputs(" only", stderr);
  for (int i = 0; i < cfg->clone_include_count; i++) {
    tmt_sanitize_terminal(cfg->clone_includes[i], clean, sizeof(clean));
    fprintf(stderr, "%s%s", i ? ", " : "; includes: ", clean);
  }
  for (int i = 0; i < cfg->clone_exclude_count; i++) {
    tmt_sanitize_terminal(cfg->clone_excludes[i], clean, sizeof(clean));
    fprintf(stderr, "%s%s", i ? ", " : "; excludes: ", clean);
  }
  fputs(")\n", stderr);
}

static int run_analyze(const tmt_config *cfg_in, tmt_mutant_list *mutants, tmt_stats *stats, bool owns_tree_lock, int *checkpoint_lock, char **prior_report) {
  /* Large (the target lists): kept off the stack; one run at a time */
  static tmt_config eff_cfg;
  eff_cfg = *cfg_in;
  const tmt_config *cfg = &eff_cfg;
  memset(stats, 0, sizeof(*stats));
  double t_start = tmt_now_sec();
  tmt_runner_install_signal_handlers();
  tmt_runner_set_private_tmpdir(!cfg->shared_tmpdir);
  note_machine_load(cfg);

  if (cfg->skip_killed_from[0] &&
      tmt_prior_kills(cfg->skip_killed_from, prior_report, &(tmt_mutant_list){0},
                      stats->baseline_error, sizeof(stats->baseline_error)) < 0) {
    stats->baseline_failed = true;
    return 1;
  }
  if (!cfg->build_cmd[0] || (!cfg->test_cmd[0] && !(cfg->test_file_cmd[0] && cfg->test_files_count))) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "analyze requires --build-cmd and --test-cmd (or --test-file-cmd with --test-files / tmt.toml)");
    return 1;
  }
  if (cfg->clone_preflight && !cfg->test_cmd[0]) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "--clone-preflight requires --test-cmd");
    return 1;
  }
  if (cfg->report_only && cfg->test_files_count && !cfg->test_file_cmd[0]) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "--report-only with --test-files requires --test-file-cmd");
    return 1;
  }
  if (!cfg->report_only && !cfg->test_cmd[0] && (cfg->source_only || cfg->profile == TMT_PROFILE_SOURCE_ONLY || cfg->audit_count > 0 || cfg->undo_changes)) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "--source-only, --audit, and --undo-changes require --test-cmd alongside --test-file-cmd");
    return 1;
  }
  if (!cfg->report_only && cfg->sanitizer_build_cmd[0] && !cfg->sanitizer_test_cmd[0] && !cfg->test_cmd[0]) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "sanitizer_build_cmd requires sanitizer_test_cmd or --test-cmd (--test-file-cmd alone is not enough)");
    return 1;
  }
  if (cfg->sanitizer_test_cmd[0] && !cfg->sanitizer_build_cmd[0]) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "sanitizer_test_cmd requires sanitizer_build_cmd");
    return 1;
  }

  char abs_proj[PATH_MAX];
  if (!realpath(cfg->project_dir, abs_proj)) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "invalid project dir '%s'", cfg->project_dir);
    return 1;
  }

  /* Reject non-baseline or unreadable --baseline / --write-baseline targets up front */
  if (cfg->baseline_path[0]) {
    char berr[256] = "";
    tmt_mutant_list empty_m = {0};
    if (tmt_baseline_apply(cfg->baseline_path, &empty_m, berr, sizeof(berr)) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s", berr);
      return 1;
    }
  }
  if (cfg->write_baseline_path[0]) {
    char berr[256] = "";
    if (tmt_baseline_validate_write_target(cfg->write_baseline_path, cfg->replace_baseline,
                                           berr, sizeof(berr)) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s", berr);
      return 1;
    }
  }

  /* Apply --since <REV> diff scope and --undo-changes revert candidates */
  tmt_mutant_list undo_mutants = {0};
  if (eff_cfg.since_rev[0]) {
    char gerr[256] = {0};
    if (tmt_git_apply_since(&eff_cfg, abs_proj, &undo_mutants, &stats->scan, gerr, sizeof(gerr)) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s", gerr);
      tmt_mutant_list_free(&undo_mutants);
      return 1;
    }
  }
  normalize_line_ranges(&eff_cfg, abs_proj);
  if (!cfg->report_only && !undo_mutants.count && (cfg->include_count || cfg->line_range_count || cfg->exclude_count)) {
    target_file_list targets;
    bool outside = false;
    if (collect_target_files(cfg, abs_proj, COLLECT_ALL_C_AND_H, &targets, &outside) != 0 || outside) {
      tfl_free(&targets);
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s",
               outside ? "target path escapes project root" : "out of memory checking targets");
      return 1;
    }
    bool final = !targets.count;
    /* A build may populate a directory, a missing literal or an unmatched glob. */
    for (int i = 0; final && !cfg->since_rev[0] && i < cfg->include_count + cfg->line_range_count; i++) {
      const char *name = i < cfg->include_count ? cfg->include_globs[i] : cfg->line_ranges[i - cfg->include_count].path;
      char path[PATH_MAX];
      snprintf(path, sizeof(path), "%s%s%s", name[0] == '/' ? "" : abs_proj, name[0] == '/' ? "" : "/", name);
      struct stat st;
      if (is_glob_pattern(name) || stat(path, &st) || S_ISDIR(st.st_mode)) final = false;
    }
    if (!cfg->include_count && !cfg->line_range_count) final = false;
    if (final) explain_selection(cfg, abs_proj, &targets, NULL, &stats->scan);
    tfl_free(&targets);
    if (final) {
      if (is_empty_since_sentinel(cfg)) {
        tmt_candidates_warn_unmatched(cfg);
        note_inconclusive(cfg, mutants, false, stats);
        stats->incomplete_selection = cfg->candidates_selected && stats->incomplete > 0;
        if (stats->incomplete) return 3;
        if (cfg->fail_on_empty || cfg->require_reached || cfg->write_baseline_path[0]) {
          fprintf(stderr, "targeted-mutation-c: %s: 0 mutants selected\n",
                  cfg->fail_on_empty ? "--fail-on-empty" : cfg->require_reached ? "--require-reached" : "--write-baseline");
          return 1;
        }
        return 0;
      }
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "no target C/header files matched --include / --lines patterns");
      return 1;
    }
  }
  if (tmt_runner_place_private_tmpdirs(abs_proj) != 0) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "TMPDIR (%s) lies inside the project, and %s/.tmt-c-work/tmp, where the commands' own TMPDIRs "
             "would go instead, cannot be made (or pass --shared-tmpdir)", tmt_runner_tmp_base(), abs_proj);
    tmt_mutant_list_free(&undo_mutants);
    return 1;
  }

  char bin_dir[1024], rt_dir[1024];
  find_self_dirs(bin_dir, rt_dir);

  char workdir[1024];
  bool temp_workdir = false;
  if (cfg->work_dir[0]) {
    char resolved[PATH_MAX];
    if (tmt_mkdir_p(cfg->work_dir) != 0 || !realpath(cfg->work_dir, resolved) || strlen(resolved) >= sizeof(workdir)) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "failed to resolve --work-dir");
      tmt_mutant_list_free(&undo_mutants);
      return 1;
    }
    memcpy(workdir, resolved, strlen(resolved) + 1);
  } else {
    /* Absolute: the build and the tests run in other directories */
    const char *tmp_base = tmt_runner_tmp_base();
    if (!tmp_base[0]) tmp_base = "/tmp";
    int wn = snprintf(workdir, sizeof(workdir), "%s/tmt-c-XXXXXX", tmp_base);
    if (wn <= 0 || (size_t)wn >= sizeof(workdir) || !mkdtemp(workdir)) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "failed to create temporary work dir");
      tmt_mutant_list_free(&undo_mutants);
      return 1;
    }
    temp_workdir = true;
  }

  char resolved[TMT_OUTPUT_MAX][PATH_MAX];
  if (cfg->clone_include_count && !resolve_replay_outputs(&eff_cfg, workdir, resolved)) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "cannot resolve output path for replay");
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_mutant_list_free(&undo_mutants);
    return 1;
  }

  if (cfg->clone_include_count > 0 && !cfg->report_only &&
      tmt_source_replay_validate_includes(cfg, abs_proj, workdir, NULL, stats->baseline_error,
                                          sizeof(stats->baseline_error))) {
    stats->baseline_failed = true;
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_mutant_list_free(&undo_mutants);
    return 1;
  }

  char link_warning[1280];
  snprintf(link_warning, sizeof(link_warning), "%s/link-args-limit", workdir);
  unlink(link_warning);
  /* A reused --work-dir must not carry an earlier build's instrumentation failures into this one, nor a record
     of its sources that was cut short */
  char signal_path[1280];
  snprintf(signal_path, sizeof(signal_path), "%s/" TMT_SIGNAL_SOURCES, workdir);
  unlink(signal_path);
  {
    char stale_failures[1280];
    snprintf(stale_failures, sizeof(stale_failures), "%s/inst-failures.log", workdir);
    unlink(stale_failures);
  }

  /* 1. Build target (instrumented via CC=tmt-cc, or record flags only for --source-only) */
  bool empty_since = is_empty_since_sentinel(cfg);
  bool is_source_only = (cfg->source_only || cfg->profile == TMT_PROFILE_SOURCE_ONLY);
  bool scan_headers = !empty_since && (cfg->include_count > 0 || cfg->line_range_count > 0 || cfg->include_headers);
  uint64_t build_id = tmt_fnv1a64(abs_proj, strlen(abs_proj)) ^ (uint64_t)getpid() ^ ((uint64_t)time(NULL) << 16);
  if (build_id == 0) build_id = 1ULL;

  char env_cc[1200], env_cxx[1200], env_wd[1200], env_pr[1200], env_rt[1200], env_bid[64], env_prof[32];
  char env_targets[1100];
  struct stat targets_id; /* the target list as written, removed after the build only if still it */
  memset(&targets_id, 0, sizeof(targets_id));
  char *targets_text = NULL; /* ... and what it held, which the build must not change */
  size_t targets_len = 0;
  snprintf(env_cxx, sizeof(env_cxx), "CXX=%s/tmt-cxx", bin_dir);
  /* Copies are built with it in every mode: it sees what a build compiles, and refuses outputs outside
     the copy */
  snprintf(eff_cfg.source_cc, sizeof(eff_cfg.source_cc), "%s/tmt-source-cc", bin_dir);
  if (is_source_only) {
    snprintf(env_cc, sizeof(env_cc), "CC=%s", cfg->source_cc);
  } else {
    snprintf(env_cc, sizeof(env_cc), "CC=%s/tmt-cc", bin_dir);
  }
  snprintf(env_wd, sizeof(env_wd), "TMT_WORK_DIR=%s", workdir);
  snprintf(env_pr, sizeof(env_pr), "TMT_PROJECT_ROOT=%s", abs_proj);
  snprintf(env_rt, sizeof(env_rt), "TMT_RUNTIME_DIR=%s", rt_dir);
  snprintf(env_bid, sizeof(env_bid), "TMT_BUILD_ID=%016" PRIx64, build_id);
  snprintf(env_prof, sizeof(env_prof), "TMT_PROFILE=%d", cfg->profile);

  /* Targets go to tmt-cc in a file: every pattern and range, whatever their number and length. Its
     name is this build's, so another run sharing --work-dir does not replace it. */
  env_targets[0] = '\0';
  if (!is_source_only) {
    tmt_strbuf tb;
    sb_init(&tb);
    bool written = true;
    /* The list is line-based: a pattern holding a newline cannot be passed */
    for (int i = 0; i < cfg->include_count && written; i++) written = !strchr(cfg->include_globs[i], '\n');
    for (int i = 0; i < cfg->exclude_count && written; i++) written = !strchr(cfg->exclude_globs[i], '\n');
    for (int i = 0; i < cfg->line_range_count && written; i++) written = !strchr(cfg->line_ranges[i].path, '\n');
    for (int i = 0; i < cfg->include_count && written; i++) written = sb_appendf(&tb, "I\t%s\n", cfg->include_globs[i]) == 0;
    for (int i = 0; i < cfg->exclude_count && written; i++) written = sb_appendf(&tb, "E\t%s\n", cfg->exclude_globs[i]) == 0;
    for (int i = 0; i < cfg->line_range_count && written; i++) {
      written = sb_appendf(&tb, "L\t%u\t%u\t%s\n", cfg->line_ranges[i].first, cfg->line_ranges[i].last,
                           cfg->line_ranges[i].path) == 0;
    }
    for (int i = 0; i < cfg->only_rule_count && written; i++) written = sb_appendf(&tb, "R\t%s\n", cfg->only_rules[i]) == 0;
    for (int i = 0; i < cfg->exclude_rule_count && written; i++) written = sb_appendf(&tb, "X\t%s\n", cfg->exclude_rules[i]) == 0;
    /* The libclang-only arguments, resolved against the project (control characters are refused
       in them, so one per line) */
    for (int i = 0; i < cfg->parse_arg_count && written; i++) {
      char resolved[TMT_PARSE_ARG_RESOLVED_LEN];
      tmt_resolve_parse_arg(abs_proj, i > 0 ? cfg->parse_args[i - 1] : NULL, cfg->parse_args[i],
                            resolved, sizeof(resolved));
      written = !strchr(resolved, '\n') && sb_appendf(&tb, "P\t%s\n", resolved) == 0;
    }
    char targets_path[1100];
    snprintf(targets_path, sizeof(targets_path), "%s/targets-%016" PRIx64 ".tsv", workdir, build_id);
    snprintf(env_targets, sizeof(env_targets), "TMT_TARGETS_FILE=%s", targets_path);
    written = written && tmt_write_file_atomic(targets_path, tb.data ? tb.data : "", tb.len) == 0 &&
              lstat(targets_path, &targets_id) == 0;
    targets_len = tb.len;
    targets_text = written ? strndup(tb.data ? tb.data : "", tb.len) : NULL;
    written = written && targets_text;
    sb_free(&tb);
    if (!written) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error),
               "failed to write the target list for tmt-cc (out of memory, or a target path holding a newline)");
      tmt_mutant_list_free(&undo_mutants);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
  }

  char env_outlog[1200], env_saved[1200] = "";
  snprintf(env_outlog, sizeof(env_outlog), "TMT_OUTPUTS_LOG=%s", cfg->outputs_log);
  if (cfg->restore_outputs && cfg->outputs_log[0]) {
    snprintf(env_saved, sizeof(env_saved), "TMT_SAVED_OUTPUTS=%s.saved", cfg->outputs_log);
    if (mkdir(env_saved + strlen("TMT_SAVED_OUTPUTS="), 0700) != 0) env_saved[0] = '\0';
  }
  if (!is_source_only && cfg->restore_outputs && !env_saved[0]) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "--restore-outputs: cannot create a directory for the replaced programs in TMPDIR or /tmp");
    free(targets_text);
    tmt_mutant_list_free(&undo_mutants);
    if (temp_workdir) rm_rf_dir(workdir);
    return 1;
  }
  char env_compiles[PATH_MAX + 32] = "", compile_key[65] = "";
  if (is_source_only || cfg->checkpoint_path[0]) {
    /* Compiles are known again in the next run only for the same build command and compiler */
    const char *real_cc = getenv("TMT_REAL_CC");
    tmt_strbuf kb;
    sb_init(&kb);
    if (sb_appendf(&kb, "%s\n%s\n%s", TMT_VERSION, real_cc ? real_cc : "", is_source_only ? "" : "instrumented\n") == 0 &&
        sb_append_str(&kb, cfg->build_cmd) == 0) {
      append_build_env_fingerprint(&kb);
      tmt_sha256_hex((const uint8_t *)kb.data, kb.len, compile_key);
      snprintf(env_compiles, sizeof(env_compiles), "TMT_COMPILE_RECORDS=%s:%s", compile_key, abs_proj);
    }
    sb_free(&kb);
  }
  const char *build_env_inst[] = {
    env_cc, env_cxx, env_wd, env_pr, env_rt, env_bid, env_prof, env_targets,
    "TMT_HEADER_CONTEXTS=1",
    cfg->outputs_log[0] ? env_outlog : NULL, NULL, NULL, NULL
  };
  size_t inst_n = 0;
  while (build_env_inst[inst_n]) inst_n++;
  if (env_saved[0]) build_env_inst[inst_n++] = env_saved;
  if (env_compiles[0]) build_env_inst[inst_n++] = env_compiles;
  const char *build_env_plain[] = {
    env_cc, env_cxx, env_wd, env_pr, env_rt, env_bid, "TMT_RECORD_CXX=1",
    env_compiles[0] ? env_compiles : NULL, NULL
  };

  if (cfg->progress && !cfg->quiet) {
    fprintf(stderr, "[tmtc] building %s target...\n", is_source_only ? "baseline" : "instrumented");
  }
  tmt_proc_result bres;
  tmt_setup_progress build_phase = tmt_setup_start(cfg, "baseline-build", 1);
  int brc = tmt_runner_exec_setup(&build_phase, cfg->build_cmd, abs_proj, is_source_only ? build_env_plain : build_env_inst,
                            cfg->build_timeout_sec, cfg->kill_grace_sec, cfg->network_none, &bres);
  time_t first_build_end = time(NULL);
  stats->baseline_build_sec = bres.elapsed_sec;
  uint32_t build_signal = 0;
  if (!is_source_only && owns_tree_lock && !cfg->keep_instrumented_outputs &&
      cfg->outputs_log[0] && brc == 0 && !bres.spawn_failed && bres.exit_code == 0 && !bres.timed_out &&
      !tmt_runner_interrupted(&build_signal)) {
    bool can_retry = true;
    if (env_targets[0]) {
      const char *path = env_targets + strlen("TMT_TARGETS_FILE=");
      struct stat now;
      size_t len = 0;
      char *text = lstat(path, &now) == 0 && S_ISREG(now.st_mode) &&
                   now.st_dev == targets_id.st_dev && now.st_ino == targets_id.st_ino
                   ? tmt_read_file(path, &len) : NULL;
      can_retry = text && len == targets_len && memcmp(text, targets_text, len) == 0;
      free(text);
    }
    if (can_retry && settle_instrumented_outputs(cfg, cfg->outputs_log, true, owns_tree_lock) > 0) {
      /* Some Make builds compare timestamps in whole seconds. A recreated
         object must be newer even when the build renamed the link output. */
      struct timespec now;
      if (clock_gettime(CLOCK_REALTIME, &now) == 0 && now.tv_sec == first_build_end) {
        long ns = 1000000000L - now.tv_nsec;
        struct timespec delay = {ns / 1000000000L, ns % 1000000000L};
        while (nanosleep(&delay, &delay) != 0 && errno == EINTR && !tmt_runner_interrupted(&build_signal)) {}
      }
      brc = tmt_runner_exec_setup(&build_phase, cfg->build_cmd, abs_proj, build_env_inst, cfg->build_timeout_sec,
                            cfg->kill_grace_sec, cfg->network_none, &bres);
      stats->baseline_build_sec += bres.elapsed_sec;
    }
  }
  stats->link_args_limit = access(link_warning, F_OK) == 0;
  if (!is_source_only && !cfg->quiet && brc == 0 && bres.exit_code == 0) note_replaced_outputs(cfg, abs_proj);
  /* Only this build reads the target list: a kept --work-dir does not collect one per run */
  bool targets_changed = false;
  if (env_targets[0]) {
    const char *tpath = env_targets + strlen("TMT_TARGETS_FILE=");
    struct stat now;
    if (lstat(tpath, &now) == 0) {
      /* tmt-cc reads it for every compile: a list the build changed may have left files it
         compiled afterwards out of the instrumentation (the build removing it fails those) */
      size_t now_len = 0;
      char *now_text = S_ISREG(now.st_mode) ? tmt_read_file(tpath, &now_len) : NULL;
      targets_changed = !now_text || now_len != targets_len || memcmp(now_text, targets_text, now_len) != 0;
      free(now_text);
      if (now.st_dev != targets_id.st_dev || now.st_ino != targets_id.st_ino) {
        /* the build put something else at its name: not ours to remove */
        if (!cfg->quiet) fprintf(stderr, "[tmtc] warning: the target list %s was replaced during the build; left in place\n", tpath);
      } else if (unlink(tpath) != 0 && errno != ENOENT && !cfg->quiet) {
        fprintf(stderr, "[tmtc] warning: could not remove the target list %s: %s\n", tpath, strerror(errno));
      }
    } else {
      /* Removed by the build: a compile after that left its file out (and a build that hides
         the failing compile succeeds) */
      targets_changed = true;
    }
  }
  free(targets_text);
  if (targets_changed && brc == 0 && !bres.spawn_failed && bres.exit_code == 0 && !bres.timed_out) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "the build changed tmt-cc's target list (TMT_TARGETS_FILE); files compiled after that may not be "
             "instrumented");
    tmt_mutant_list_free(&undo_mutants);
    if (temp_workdir) rm_rf_dir(workdir);
    return 1;
  }
  if (brc != 0 || bres.spawn_failed || bres.exit_code != 0 || bres.timed_out) {
    stats->baseline_failed = true;
    char limit[200];
    time_limit_note(bres.timed_out, cfg->build_timeout_sec, "--build-timeout", "build_timeout", limit, sizeof(limit));
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "%s build failed (exit=%d%s): %s",
             is_source_only ? "baseline" : "instrumented", bres.exit_code, limit, bres.stderr_tail);
    tmt_mutant_list_free(&undo_mutants);
    if (temp_workdir) rm_rf_dir(workdir);
    return 1;
  }

  /* 2. Collect sites from link-time manifests and/or direct AST scan (headers & --source-only) */
  tmt_site_list sites = {0};
  uint64_t manifest_bid = build_id;
  bool obj_mismatch = false;
  int manifest_count = 0;
  size_t linked_sites = 0; /* those of the instrumented programs */
  size_t direct_files_scanned = 0;
  bool rejected_outside = false;

  if (!is_source_only) {
    load_manifests(workdir, build_id, &manifest_bid, &sites, &obj_mismatch, &manifest_count);
    linked_sites = sites.count;
  }
  if (!undo_mutants.count && (cfg->include_count || cfg->line_range_count || cfg->exclude_count)) {
    target_file_list targets;
    bool outside = false;
    int rc = collect_target_files(cfg, abs_proj, COLLECT_ALL_C_AND_H, &targets, &outside);
    if (!rc && !outside) explain_selection(cfg, abs_proj, &targets, &sites, &stats->scan);
    bool empty = !targets.count;
    tfl_free(&targets);
    if (rc || outside || (empty && !linked_sites && !is_empty_since_sentinel(cfg))) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s",
               rc ? "out of memory checking targets" : outside ? "target path escapes project root" :
               "no target C/header files matched --include / --lines patterns");
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
  }

  /* Direct scan parses each file individually as main file (never cross-attribute included headers) */
  tmt_scan_opts direct_sopts = {
    .project_root = abs_proj,
    .profile = cfg->profile,
    .source_only = is_source_only,
    .include_headers = false,
    .line_ranges = cfg->line_ranges,
    .line_range_count = cfg->line_range_count
  };

  if (is_source_only) {
    if (!empty_since) {
      target_file_list tfiles;
      if (collect_target_files(cfg, abs_proj, COLLECT_ALL_C_AND_H, &tfiles, &rejected_outside) != 0) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory collecting target files");
        tmt_mutant_list_free(&undo_mutants);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      if (rejected_outside) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "target path escapes project root '%s'", abs_proj);
        tfl_free(&tfiles);
        tmt_mutant_list_free(&undo_mutants);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      size_t context_count = 0;
      tmt_header_context *contexts = tmt_header_contexts_load(workdir, build_id, &context_count, NULL);
      if (compile_key[0]) contexts = tmt_compile_records_merge(abs_proj, compile_key, contexts, &context_count, NULL);
      for (size_t i = 0; i < tfiles.count; i++) {
        tmt_site_list fsites;
        const char *path = tfiles.items[i].abs_path;
        const tmt_header_context *context = NULL;
        if (is_header_ext(path)) {
          context = tmt_header_context_find(contexts, context_count, path);
        } else {
          context = tmt_source_context_find(contexts, context_count, path);
          if (context) path = context->input_path;
        }
        if (!context && !is_header_ext(path)) context = tmt_header_context_find(contexts, context_count, path);
        int scan_rc = scan_single_file_direct(cfg, abs_proj, path, tfiles.items[i].rel_path,
                                              &direct_sopts, &fsites, &stats->scan, context,
                                              cfg_in->since_rev[0] && !cfg_in->include_count);
        if (!context && fsites.parse_errors && !cfg->quiet) {
          fprintf(stderr, "[tmtc] no matching compile through CC in this build. Rebuild the target or supply --parse-arg flags. "
                          "--fail-on-parse-error rejects a partial scan.\n");
        }
        if (scan_rc != 0 || (fsites.count == 0 && fsites.parse_errors > 0)) {
          stats->baseline_failed = true;
          format_parse_failure(stats->baseline_error, sizeof(stats->baseline_error), "",
                               tfiles.items[i].rel_path, &fsites);
          tmt_site_list_free(&fsites);
          tmt_header_contexts_free(contexts, context_count);
          tfl_free(&tfiles);
          tmt_mutant_list_free(&undo_mutants);
          tmt_site_list_free(&sites);
          if (temp_workdir) rm_rf_dir(workdir);
          return 1;
        }
        if (fsites.parse_errors > 0 && !cfg->quiet) {
          fprintf(stderr, "[tmtc] warning: '%s' had %u libclang parse diagnostic(s) during direct scan (results may be partial)\n",
                  tfiles.items[i].rel_path, fsites.parse_errors);
          warn_direct_scan_diags(&fsites);
        }
        direct_files_scanned++;
        for (size_t k = 0; k < fsites.count; k++) {
          fsites.items[k].site_id = TMT_RT_MAX_SITES;
          fsites.items[k].probe_eligible = 0;
          if (tmt_site_list_push(&sites, &fsites.items[k]) != 0) {
            stats->baseline_failed = true;
            snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory storing mutation sites");
            tmt_site_list_free(&fsites);
            tmt_header_contexts_free(contexts, context_count);
            tfl_free(&tfiles);
            tmt_mutant_list_free(&undo_mutants);
            tmt_site_list_free(&sites);
            if (temp_workdir) rm_rf_dir(workdir);
            return 1;
          }
        }
        tmt_site_list_free(&fsites);
      }
      tmt_header_contexts_free(contexts, context_count);
      tfl_free(&tfiles);
    }
  } else {
    tmt_strbuf scanned;
    sb_init(&scanned);
    tmt_scan_records_load_paths(workdir, build_id, &stats->scan, &scanned);
    if (!empty_since) check_explicit_scans(cfg, abs_proj, &scanned, &stats->scan);
    sb_free(&scanned);
    if (!cfg->quiet) tmt_scan_summary_warn(&stats->scan, stderr);
    /* Directly scan explicitly targeted headers (or all project headers with --include-headers) for source-replay */
    if (scan_headers) {
      target_file_list hfiles;
      if (collect_target_files(cfg, abs_proj, COLLECT_HEADERS_ONLY, &hfiles, &rejected_outside) != 0) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory collecting target headers");
        tmt_mutant_list_free(&undo_mutants);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      if (rejected_outside) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "target path escapes project root '%s'", abs_proj);
        tfl_free(&hfiles);
        tmt_mutant_list_free(&undo_mutants);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      size_t context_count = 0;
      tmt_header_context *contexts = hfiles.count ? tmt_header_contexts_load(workdir, build_id, &context_count, NULL) : NULL;
      for (size_t i = 0; i < hfiles.count; i++) {
        tmt_site_list hsites;
        const tmt_header_context *context = tmt_header_context_find(contexts, context_count, hfiles.items[i].abs_path);
        int scan_rc = scan_single_file_direct(cfg, abs_proj, hfiles.items[i].abs_path, hfiles.items[i].rel_path,
                                              &direct_sopts, &hsites, &stats->scan, context,
                                              cfg_in->since_rev[0] && !cfg_in->include_count);
        if (scan_rc != 0 || (hsites.count == 0 && hsites.parse_errors > 0)) {
          stats->baseline_failed = true;
          format_parse_failure(stats->baseline_error, sizeof(stats->baseline_error), "header ",
                               hfiles.items[i].rel_path, &hsites);
          tmt_site_list_free(&hsites);
          tmt_header_contexts_free(contexts, context_count);
          tfl_free(&hfiles);
          tmt_mutant_list_free(&undo_mutants);
          tmt_site_list_free(&sites);
          if (temp_workdir) rm_rf_dir(workdir);
          return 1;
        }
        if (hsites.parse_errors > 0 && !cfg->quiet) {
          fprintf(stderr, "[tmtc] warning: '%s' had %u libclang parse diagnostic(s) during direct scan (results may be partial)\n",
                  hfiles.items[i].rel_path, hsites.parse_errors);
          warn_direct_scan_diags(&hsites);
        }
        direct_files_scanned++;
        for (size_t k = 0; k < hsites.count; k++) {
          hsites.items[k].site_id = TMT_RT_MAX_SITES;
          hsites.items[k].probe_eligible = 0;
          if (tmt_site_list_push(&sites, &hsites.items[k]) != 0) {
            stats->baseline_failed = true;
            snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory storing header mutation sites");
            tmt_site_list_free(&hsites);
            tmt_header_contexts_free(contexts, context_count);
            tfl_free(&hfiles);
            tmt_mutant_list_free(&undo_mutants);
            tmt_site_list_free(&sites);
            if (temp_workdir) rm_rf_dir(workdir);
            return 1;
          }
        }
        tmt_site_list_free(&hsites);
      }
      tmt_header_contexts_free(contexts, context_count);
      tfl_free(&hfiles);
    }
  }
  stats->total_sites = count_unique_sites(&sites);

  /* Expand sites into mutants respecting rule/candidate/shard filters */
  size_t undo_count_before = undo_mutants.count;
  tmt_mutant_list all_mutants = {0};
  const bool narrow = cfg->profile == TMT_PROFILE_TARGETED || cfg->profile == TMT_PROFILE_LOGIC;
  tmt_unswitched_count unswitched = {0};
  for (size_t i = 0; i < sites.count; i++) {
    size_t first = all_mutants.count;
    tmt_expand_site_mutants(&sites.items[i], manifest_bid, cfg->profile, is_source_only, source_margins_requested(cfg), &all_mutants);
    if (narrow && !is_source_only) note_unswitched(cfg, &sites.items[i], &all_mutants, first, &unswitched);
  }
  for (size_t i = 0; i < undo_mutants.count; i++) {
    tmt_mutant_list_push(&all_mutants, &undo_mutants.items[i]);
  }
  tmt_mutant_list_free(&undo_mutants);
  /* Manifests arrive in an order that changes from build to build; shards, the checkpoint
     fingerprint and the report need one that depends on the source alone */
  sort_mutants_by_source_position(&all_mutants);
  /* Copies of one source mutant share an ID and a shard, so no shard sees half of a mutant */
  size_t *source_ordinal = normalize_copy_ids(&all_mutants);
  if (!source_ordinal && all_mutants.count > 0) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory normalising mutant IDs");
    tmt_mutant_list_free(&all_mutants);
    tmt_site_list_free(&sites);
    if (temp_workdir) rm_rf_dir(workdir);
    return 1;
  }
  size_t chosen = 0;
  for (size_t i = 0; i < all_mutants.count; i++) {
    tmt_mutant *m = &all_mutants.items[i];
    const bool filtered = rule_filtered(cfg, m->rule);
    const bool selected = tmt_candidate_matches(cfg, m, filtered);
    if (filtered) { stats->scan.filtered_by_rule++; continue; }
    if (!selected) { stats->scan.filtered_by_selection++; continue; }
    if (chosen != i) all_mutants.items[chosen] = *m;
    source_ordinal[chosen++] = source_ordinal[i];
  }
  all_mutants.count = chosen;
  tmt_candidates_warn_unmatched(cfg);
  /* Before anything can run a mutant, and before the shards part: whether the run is refused is the same in
     each of them. --report-only runs no mutant, but its checkpoint is that of a run that does */
  tmt_compile_checks compiled = { .build_id = build_id };
  char *signal_sources = NULL;
  /* The build can put anything there: a FIFO would block the open, outside every timeout */
  const int signal_fd = is_source_only ? -1 : open(signal_path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (signal_fd >= 0) {
    struct stat signal_st;
    if (fstat(signal_fd, &signal_st) == 0 && S_ISREG(signal_st.st_mode)) signal_sources = read_fd_all(signal_fd, &compiled.len);
    close(signal_fd);
  }
  compiled.text = signal_sources; /* none: every source that was compiled with probes is refused */
  char refusal[sizeof(stats->baseline_error)] = "";
  const uint32_t signal_plan = tmt_refuse_signal_targets(cfg, abs_proj, is_source_only ? NULL : &compiled, &all_mutants,
                                                         refusal, sizeof(refusal));
  free(signal_sources);
  for (size_t i = 0; i < all_mutants.count; i++) {
    if (cfg->shard_count > 0 && ((int)(source_ordinal[i] % (size_t)cfg->shard_count) + 1) != cfg->shard_index) {
      stats->scan.filtered_by_selection++;
      continue;
    }
    tmt_mutant_list_push(mutants, &all_mutants.items[i]);
    /* once for a source compiled into several objects: its copies stand together */
    if (i == 0 || source_ordinal[i] != source_ordinal[i - 1]) count_unswitched(&all_mutants.items[i], &unswitched);
  }
  report_unswitched(cfg, &unswitched);
  free(source_ordinal);
  tmt_mutant_list_free(&all_mutants);
  if (!cfg->report_only && signal_plan == TMT_SIGNAL_REFUSE_RUN) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "%s", refusal);
    (void)collapse_build_copies(mutants, NULL, false, false, is_source_only, true, stats);
    compute_stats(mutants, stats);
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 1;
  }

  /* Detect instrumentation failures logged by tmt-cc (only relevant when tmt-cc was used) */
  bool has_inst_failures = false;
  if (!is_source_only) {
    char ifail_path[1280];
    snprintf(ifail_path, sizeof(ifail_path), "%s/inst-failures.log", workdir);
    struct stat ifst;
    has_inst_failures = (stat(ifail_path, &ifst) == 0 && ifst.st_size > 0);
  }

  if (obj_mismatch || has_inst_failures) {
    if (has_inst_failures) {
      char first_failure[500];
      read_first_inst_failure(workdir, first_failure, sizeof(first_failure));
      snprintf(stats->incomplete_reason, sizeof(stats->incomplete_reason),
               "tmt-cc could not instrument a target source (first: %s)", first_failure);
      if (!cfg->quiet) {
        fprintf(stderr, "[tmtc] error: %s; results would be partial, reporting incomplete\n", stats->incomplete_reason);
      }
    } else {
      snprintf(stats->incomplete_reason, sizeof(stats->incomplete_reason), "linked object SHA-256 mismatch with sidecar");
    }
    if (mutants->count == 0) {
      stats->incomplete = 1;
    } else {
      for (size_t i = 0; i < mutants->count; i++) {
        if (mutants->items[i].verdict == TMT_V_IGNORED) continue;
        mutants->items[i].verdict = TMT_V_ERROR;
        snprintf(mutants->items[i].detail, sizeof(mutants->items[i].detail),
                 "%s", obj_mismatch ? "linked object SHA-256 mismatch with sidecar" : "instrumentation failed for target source");
      }
      (void)collapse_build_copies(mutants, NULL, false, false, is_source_only, true, stats);
      compute_stats(mutants, stats);
      if (stats->incomplete == 0) stats->incomplete = 1; /* all ignored: the run is incomplete all the same */
    }
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 3;
  }

  /* 2b. Diagnose missing C instrumentation (even when mixed with headers) and unmatched target patterns */
  if (!empty_since) {
    if (!is_source_only && linked_sites == 0 && workdir_has_build_sidecar_sites(workdir, build_id)) {
      snprintf(stats->incomplete_reason, sizeof(stats->incomplete_reason), "%s",
               manifest_count == 0
                 ? "instrumented objects with mutation sites were compiled, but no linked manifest was produced"
                 : "instrumented objects with mutation sites were compiled, but no program linked through $CC holds any "
                   "of them (an object changed after its compile, or a target the build does not link)");
      if (!cfg->quiet) {
        fprintf(stderr, "[tmtc] error: %s; reporting incomplete\n", stats->incomplete_reason);
      }
      stats->incomplete = 1;
      if (temp_workdir) rm_rf_dir(workdir);
      tmt_site_list_free(&sites);
      return 3;
    }
    if (!is_source_only && manifest_count == 0) {
      target_file_list cfiles;
      bool c_outside = false;
      if (collect_target_files(cfg, abs_proj, COLLECT_C_ONLY, &cfiles, &c_outside) != 0) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory checking C targets");
        if (temp_workdir) rm_rf_dir(workdir);
        tmt_site_list_free(&sites);
        return 1;
      }
      size_t matched_c = cfiles.count;
      tfl_free(&cfiles);
      if (c_outside) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "target path escapes project root '%s'", abs_proj);
        if (temp_workdir) rm_rf_dir(workdir);
        tmt_site_list_free(&sites);
        return 1;
      }
      if (matched_c > 0 || (direct_files_scanned == 0 && sites.count == 0 && undo_count_before == 0 &&
                            cfg->include_count == 0 && cfg->line_range_count == 0)) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "no instrumented build artifacts recorded by tmt-cc (build command may ignore CC/CXX or reuse stale objects after a previous run; remove only the target object or use make -W path/to/target.c before trying a clean build or --source-only)");
        if (temp_workdir) rm_rf_dir(workdir);
        tmt_site_list_free(&sites);
        return 1;
      }
    }
    if (sites.count == 0 && undo_count_before == 0 &&
        (cfg->include_count > 0 || cfg->line_range_count > 0) && direct_files_scanned == 0) {
      target_file_list any_files;
      bool any_outside = false;
      if (collect_target_files(cfg, abs_proj, COLLECT_ALL_C_AND_H, &any_files, &any_outside) != 0) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory checking target patterns");
        if (temp_workdir) rm_rf_dir(workdir);
        tmt_site_list_free(&sites);
        return 1;
      }
      size_t matched_any = any_files.count;
      tfl_free(&any_files);
      if (any_outside) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "target path escapes project root '%s'", abs_proj);
        if (temp_workdir) rm_rf_dir(workdir);
        tmt_site_list_free(&sites);
        return 1;
      }
      if (matched_any == 0) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "no target C/header files matched --include / --lines patterns");
        if (temp_workdir) rm_rf_dir(workdir);
        tmt_site_list_free(&sites);
        return 1;
      }
    }
  }

  /* 2c. No sites at all while libclang failed on a target: report the parse failure, not an empty result */
  if (sites.count == 0 && undo_count_before == 0 && stats->scan.parse_error_files > 0) {
    stats->baseline_failed = true;
    format_unparsed_zero_sites(stats->baseline_error, sizeof(stats->baseline_error), &stats->scan,
                               "check that the build passes the needed -I/-D/-std flags to $CC");
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 1;
  }

  if (cfg->fail_on_empty && !cfg->report_only && mutants->count == 0) {
    fprintf(stderr, "targeted-mutation-c: --fail-on-empty: 0 mutants selected%s\n",
            stats->scan.skipped_profile ? ", try --full" : ", check targets and filters");
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 1;
  }

  /* Reject source-replay mutants when --test-cmd is omitted (would run empty shell command) */
  if (!is_source_only && mutants->count) {
    check_included_sources(mutants, abs_proj, workdir, build_id, cfg->quiet);
  }
  bool any_source_replay_needed = false;
  bool has_probe_sites = false;
  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if (m->verdict != 0) continue;
    if (mutant_uses_source_replay(m, is_source_only)) {
      any_source_replay_needed = true;
    } else {
      has_probe_sites = true;
    }
  }
  /* A source compiled into several objects is judged by rebuilding it once the tests turn out to
     run more than one copy, which is only known after the baseline: be ready for it */
  bool has_build_copies = mutant_list_has_build_copies(mutants);
  if (has_build_copies) any_source_replay_needed = true;
  if (!cfg->report_only && any_source_replay_needed && !cfg->test_cmd[0]) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error),
             "%s",
             has_build_copies
               ? "a target source is compiled into several objects; its mutants may be judged by rebuilding "
                 "the source, which requires --test-cmd (--test-file-cmd alone is not enough)"
               : "source-replay mutants require --test-cmd (cannot evaluate source-replay with --test-file-cmd alone)");
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 1;
  }

  if (cfg->report_only) hash_mutant_sources(mutants, abs_proj, is_source_only);

  /* 3. Check that the baseline passes, and collect traces if any mutant needs a probe */
  trace_summary base_ts;
  if (trace_summary_init_full(&base_ts) != 0) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory allocating baseline trace slots");
    if (temp_workdir) rm_rf_dir(workdir);
    tmt_site_list_free(&sites);
    return 1;
  }

  test_file_cov *tf_cov = NULL;
  size_t tf_count = 0;
  tmt_strbuf formatted_tf_cmd;
  sb_init(&formatted_tf_cmd);
  bool use_test_files = (cfg->test_file_cmd[0] && cfg->test_files_count && (cfg->report_only || !is_source_only));
  if (use_test_files) {
    target_file_list tfl = {0};
    if (walk_test_files(abs_proj, abs_proj, cfg, 0, &tfl) != 0) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory collecting --test-files");
      tfl_free(&tfl);
      trace_summary_free(&base_ts);
      free(tf_cov);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
    if (tfl.count > 1) qsort(tfl.items, tfl.count, sizeof(target_file), cmp_target_file);
    if (!cfg->quiet) {
      fprintf(stderr, "[tmtc] selected %zu test files", tfl.count);
      for (size_t i = 0; i < tfl.count && i < 5; i++) {
        char clean[512];
        tmt_sanitize_terminal(tfl.items[i].rel_path, clean, sizeof(clean));
        fprintf(stderr, "%s%s", i ? ", " : ": ", clean);
      }
      fputs(tfl.count > 5 ? ", ...\n" : "\n", stderr);
    }
    if (tfl.count == 0) {
      tfl_free(&tfl);
      if (cfg->report_only || !cfg->test_cmd[0]) {
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "no test files matched --test-files '%s'", cfg->test_files_glob[0]);
        trace_summary_free(&base_ts);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      use_test_files = false;
    } else {
      tf_cov = (test_file_cov *)calloc(tfl.count, sizeof(test_file_cov));
      if (!tf_cov) {
        tfl_free(&tfl);
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory allocating test file coverage");
        trace_summary_free(&base_ts);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      tf_count = tfl.count;
      for (size_t ti = 0; ti < tf_count; ti++) {
        snprintf(tf_cov[ti].rel_path, sizeof(tf_cov[ti].rel_path), "%s", tfl.items[ti].rel_path);
      }
      tfl_free(&tfl);
    }
  }

  if (cfg->progress && !cfg->quiet) {
    fprintf(stderr, "[tmtc] running baseline test suite (%zu sites, %zu mutants)...\n",
            sites.count, mutants->count);
  }

  /* With --source-only and --clone-exclude, if at least one mutant will be rebuilt in a build copy,
     the build copy check runs the unmutated build and test in the exact replay environment. Skip
     the duplicate project-dir baseline test to avoid running heavy tests (e.g. formal proofs) twice. */
  bool skip_proj_baseline = false;
  bool stamp_tree = cfg->jobs > 1 && has_probe_sites && !cfg->report_only;
  uint64_t tree_before = stamp_tree ? tree_stamp(abs_proj, workdir, 0) : 0;
  if (!use_test_files && is_source_only && !has_probe_sites && !cfg->report_only && cfg->clone_exclude_count > 0) {
    for (size_t mi = 0; mi < mutants->count; mi++) {
      if (copy_may_rewrite(cfg, abs_proj, workdir, is_source_only, &mutants->items[mi])) {
        skip_proj_baseline = true;
        break;
      }
    }
  }
  if (cfg->clone_preflight && !skip_proj_baseline) {
    double seconds = 0;
    print_copy_check(cfg, "preflight");
    (void)tmt_source_replay_take_snapshot(cfg, abs_proj, workdir);
    int rc = tmt_source_replay_check_copy(cfg, abs_proj, workdir, cfg->baseline_timeout_sec,
                                          "--baseline-timeout", NULL, NULL, 0, false, &seconds, NULL, 0,
                                          stats->baseline_error, sizeof(stats->baseline_error));
    tmt_source_replay_drop_snapshot();
    if (rc) {
      stats->baseline_failed = true;
      sb_free(&formatted_tf_cmd);
      free(tf_cov);
      trace_summary_free(&base_ts);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
  }

  if (use_test_files) {
    tmt_setup_progress files_phase = tmt_setup_start(cfg, "test-files", tf_count);
    double total_bsec = 0.0;
    if (format_test_file_cmd(cfg->test_file_cmd, &formatted_tf_cmd) != 0) {
      sb_free(&formatted_tf_cmd);
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory formatting test_file_cmd");
      free(tf_cov);
      trace_summary_free(&base_ts);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
    for (size_t ti = 0; ti < tf_count; ti++) {
      char f_tdir[1280], f_env_td[1400], f_env_tf[768];
      if (has_probe_sites) {
        snprintf(f_tdir, sizeof(f_tdir), "%s/trace-base-tf-%zu", workdir, ti);
        tmt_mkdir_p(f_tdir);
        snprintf(f_env_td, sizeof(f_env_td), "TMT_C_TRACE_DIR=%s", f_tdir);
      } else {
        snprintf(f_env_td, sizeof(f_env_td), "TMT_C_TRACE_DIR=");
      }
      snprintf(f_env_tf, sizeof(f_env_tf), "TMT_TEST_FILE=%s", tf_cov[ti].rel_path);
      const char *f_env[] = { f_env_td, f_env_tf, NULL };

      tmt_proc_result tres;
      files_phase.failure_log = true;
      files_phase.done = ti;
      int trc = tmt_runner_exec_setup(&files_phase, formatted_tf_cmd.data, abs_proj, f_env, cfg->baseline_timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres);
      tf_cov[ti].baseline_sec = tres.elapsed_sec;
      total_bsec += tres.elapsed_sec;
      if (trc != 0 || tres.spawn_failed || tres.exit_code != 0 || tres.timed_out) {
        sb_free(&formatted_tf_cmd);
        stats->baseline_failed = true;
        char limit[200];
        time_limit_note(tres.timed_out, cfg->baseline_timeout_sec, "--baseline-timeout", "baseline_timeout", limit,
                        sizeof(limit));
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "baseline test file '%s' failed (exit=%d, timed_out=%d%s): %s",
                 tf_cov[ti].rel_path, tres.exit_code, tres.timed_out ? 1 : 0, limit, tres.failure_log[0] ? tres.failure_log : tres.stderr_tail);
        free(tf_cov);
        trace_summary_free(&base_ts);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      if (!has_probe_sites) continue;
      trace_summary fts;
      if (trace_summary_init_full(&fts) != 0) {
        sb_free(&formatted_tf_cmd);
        stats->baseline_failed = true;
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory allocating per-file trace slots");
        free(tf_cov);
        trace_summary_free(&base_ts);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
      collect_trace_dir(f_tdir, manifest_bid, tres.stderr_tail, tres.saw_rt_err, &fts);
      base_ts.start_count += fts.start_count;
      base_ts.expected_build_starts += fts.expected_build_starts;
      base_ts.done_count += fts.done_count;
      if (fts.expected_build_starts == 0 || fts.done_count == 0) {
        /* A test file that did not complete an instrumented build trace cannot prove unreached/input-gap */
        base_ts.any_missing_done = true;
      }
      if (fts.any_missing_done) {
        if (base_ts.missing_done_pid == 0) {
          base_ts.missing_done_pid = fts.missing_done_pid;
          snprintf(base_ts.missing_done_prog, sizeof(base_ts.missing_done_prog), "%s", fts.missing_done_prog);
        }
        base_ts.any_missing_done = true;
      }
      if (fts.any_missing_fork_done) {
        base_ts.any_missing_fork_done = true;
        base_ts.missing_fork_done_count += fts.missing_fork_done_count;
        base_ts.missing_exec_done_count += fts.missing_exec_done_count;
        tf_cov[ti].has_missing_fork_done = true;
      }
      if (fts.any_alive_fork_child) {
        base_ts.any_alive_fork_child = true;
        base_ts.alive_fork_child_count += fts.alive_fork_child_count;
        tf_cov[ti].has_missing_fork_done = true;
      }
      if (fts.any_late_obs) {
        base_ts.any_late_obs = true;
        tf_cov[ti].has_missing_fork_done = true;
      }
      if (fts.any_corrupt_done) base_ts.any_corrupt_done = true;
      if (fts.any_error_marker) base_ts.any_error_marker = true;
      if (fts.any_overflow_or_reentrant) base_ts.any_overflow_or_reentrant = true;
      for (uint32_t sid = 0; sid < TMT_RT_MAX_SITES; sid++) {
        if (fts.slots[sid].reached || fts.slots[sid].count > 0) {
          tfc_set_bit(&tf_cov[ti], sid);
          tmt_rt_slot_merge(&base_ts.slots[sid], &fts.slots[sid]);
        }
      }
      trace_summary_free(&fts);
      rm_rf_dir(f_tdir);
    }
    stats->baseline_sec = total_bsec;
    /* If source-replay or --audit will invoke --test-cmd, verify --test-cmd passes baseline too */
    if (!cfg->report_only && (any_source_replay_needed || cfg->audit_count > 0) && cfg->test_cmd[0]) {
      const char *ctrl_env[] = { NULL };
      tmt_proc_result full_tres;
      tmt_setup_progress suite = tmt_setup_start(cfg, "baseline-test", 1);
      suite.failure_log = true;
      int ftrc = tmt_runner_exec_setup(&suite, cfg->test_cmd, abs_proj, ctrl_env, cfg->baseline_timeout_sec, cfg->kill_grace_sec, cfg->network_none, &full_tres);
      stats->baseline_sec += full_tres.elapsed_sec;
      if (ftrc != 0 || full_tres.spawn_failed || full_tres.exit_code != 0 || full_tres.timed_out) {
        sb_free(&formatted_tf_cmd);
        stats->baseline_failed = true;
        char limit[200];
        time_limit_note(full_tres.timed_out, cfg->baseline_timeout_sec, "--baseline-timeout", "baseline_timeout", limit,
                        sizeof(limit));
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "baseline --test-cmd failed (exit=%d, timed_out=%d%s): %s",
                 full_tres.exit_code, full_tres.timed_out ? 1 : 0, limit, full_tres.failure_log[0] ? full_tres.failure_log : full_tres.stderr_tail);
        free(tf_cov);
        trace_summary_free(&base_ts);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return 1;
      }
    }
  } else if (!skip_proj_baseline) {
    char base_tdir[1280], env_tdir[1400] = "TMT_C_TRACE_DIR=";
    if (has_probe_sites) {
      snprintf(base_tdir, sizeof(base_tdir), "%s/trace-baseline", workdir);
      tmt_mkdir_p(base_tdir);
      snprintf(env_tdir, sizeof(env_tdir), "TMT_C_TRACE_DIR=%s", base_tdir);
    }
    const char *base_env[] = { env_tdir, NULL };

    tmt_proc_result tres;
    tmt_setup_progress suite = tmt_setup_start(cfg, "baseline-test", 1);
    suite.failure_log = true;
    int trc = tmt_runner_exec_setup(&suite, cfg->test_cmd, abs_proj, base_env, cfg->baseline_timeout_sec, cfg->kill_grace_sec, cfg->network_none, &tres);
    stats->baseline_sec = tres.elapsed_sec;

    if (trc != 0 || tres.spawn_failed || tres.exit_code != 0 || tres.timed_out) {
      stats->baseline_failed = true;
      char limit[200];
      time_limit_note(tres.timed_out, cfg->baseline_timeout_sec, "--baseline-timeout", "baseline_timeout", limit,
                      sizeof(limit));
      snprintf(stats->baseline_error, sizeof(stats->baseline_error),
               "baseline test suite failed (exit=%d, timed_out=%d%s): %s",
               tres.exit_code, tres.timed_out ? 1 : 0, limit, tres.failure_log[0] ? tres.failure_log : tres.stderr_tail);
      free(tf_cov);
      trace_summary_free(&base_ts);
      if (temp_workdir) rm_rf_dir(workdir);
      tmt_site_list_free(&sites);
      return 1;
    }

    if (has_probe_sites) collect_trace_dir(base_tdir, manifest_bid, tres.stderr_tail, tres.saw_rt_err, &base_ts);
  }

  bool tests_write = stamp_tree && tree_stamp(abs_proj, workdir, 0) != tree_before;

  bool baseline_trace_incomplete = tmt_baseline_is_incomplete(
      is_source_only, has_probe_sites,
      base_ts.expected_build_starts, base_ts.done_count,
      base_ts.any_missing_done, base_ts.any_corrupt_done,
      base_ts.any_error_marker, base_ts.any_overflow_or_reentrant);

  if (baseline_trace_incomplete) {
    /* A signal during the baseline (its shell trapped it and exited 0, a traced child died
       without .done): the mutants were not judged, not judged wrong; the caller reports the run
       interrupted and them unevaluated */
    uint32_t base_sig = 0;
    bool base_interrupted = tmt_runner_interrupted(&base_sig);
    for (size_t i = 0; i < mutants->count && !base_interrupted; i++) {
      if (mutants->items[i].verdict == TMT_V_IGNORED) continue;
      mutants->items[i].verdict = TMT_V_ERROR;
      snprintf(mutants->items[i].evidence, sizeof(mutants->items[i].evidence), "static");
      char who[96] = "";
      if (!base_ts.start_count && !base_ts.any_corrupt_done && !base_ts.any_error_marker &&
          !base_ts.any_overflow_or_reentrant) {
        snprintf(who, sizeof(who), "; check that child processes inherit TMT_C_TRACE_DIR and TMT_C_MUTANT");
      }
      if (base_ts.any_missing_done && base_ts.missing_done_pid > 0) {
        snprintf(who, sizeof(who), "; no .done from %s (pid %ld), stopped before it exited?",
                 base_ts.missing_done_prog[0] ? base_ts.missing_done_prog : "a program", base_ts.missing_done_pid);
      }
      snprintf(mutants->items[i].detail, sizeof(mutants->items[i].detail),
               "baseline trace incomplete (starts=%d expected_build=%d missing_done=%d corrupt=%d err=%d ovf=%d)%s; "
               "is another build or test running in this tree?",
               base_ts.start_count, base_ts.expected_build_starts,
               base_ts.any_missing_done ? 1 : 0, base_ts.any_corrupt_done ? 1 : 0,
               base_ts.any_error_marker ? 1 : 0, base_ts.any_overflow_or_reentrant ? 1 : 0, who);
    }
    (void)collapse_build_copies(mutants, NULL, false, false, is_source_only, true, stats);
    compute_stats(mutants, stats);
    stats->total_sec = tmt_now_sec() - t_start;
    stats->setup_sec = stats->total_sec; /* no mutant ran */
    trace_summary_free(&base_ts);
    sb_free(&formatted_tf_cmd);
    free(tf_cov);
    tmt_site_list_free(&sites);
    if (temp_workdir) rm_rf_dir(workdir);
    return 3;
  }

  bool any_fork_incomplete = base_ts.any_missing_fork_done || base_ts.any_alive_fork_child || base_ts.any_late_obs;
  if (any_fork_incomplete && !cfg->quiet) {
    if (base_ts.any_missing_fork_done && base_ts.any_alive_fork_child) {
      fprintf(stderr,
              "[tmtc] note: %d forked child trace(s) exited without .done and %d alive un-exec'd child group(s) remained; "
              "disabling baseline shortcuts and replaying probe mutants\n",
              base_ts.missing_fork_done_count, base_ts.alive_fork_child_count);
    } else if (base_ts.any_missing_fork_done) {
      fprintf(stderr,
              "[tmtc] note: %d forked or started child trace(s) exited without .done (e.g. exec/_exit/a signal; "
              "%d started by a traced process); disabling baseline shortcuts and replaying probe mutants\n",
              base_ts.missing_fork_done_count, base_ts.missing_exec_done_count);
    } else if (base_ts.any_alive_fork_child) {
      fprintf(stderr,
              "[tmtc] note: %d alive un-exec'd forked child group(s) still running at baseline exit; "
              "disabling baseline shortcuts and replaying probe mutants\n",
              base_ts.alive_fork_child_count);
    } else if (base_ts.any_late_obs) {
      fprintf(stderr,
              "[tmtc] note: probe observation(s) occurred during process teardown (atexit/destructor) after flush; "
              "disabling baseline shortcuts and replaying probe mutants\n");
    }
  }

  /* 3b. One source compiled into several objects yields several copies of each mutant: evaluate
     one per source mutant (see tmt_merge_policy.h) */
  if (collapse_build_copies(mutants, &base_ts, tmt_baseline_shortcuts_allowed(false, any_fork_incomplete),
                            cfg->verify_unreached, is_source_only, cfg->quiet, stats) != 0) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory grouping build copies");
    trace_summary_free(&base_ts);
    sb_free(&formatted_tf_cmd);
    free(tf_cov);
    tmt_site_list_free(&sites);
    if (temp_workdir) rm_rf_dir(workdir);
    return 1;
  }
  if (stats->merged_build_copies > 0 && !cfg->quiet) {
    fprintf(stderr,
            "[tmtc] note: %u duplicate mutant copie(s) from sources compiled into several objects were folded "
            "into one finding per source mutant\n", stats->merged_build_copies);
  }

  /* Record merged baseline translation units so isolated source replays can verify target recompilation. */
  write_baseline_tus_file(workdir, build_id, abs_proj, compile_key);

  /* 4. Apply checkpoint with full fingerprint (only when --checkpoint is configured) */
  char ckpt_fp[65] = {0};
  /* A signal during the baseline that its tests trapped (exit 0): the baseline is not known good,
     so no saved verdict is applied to it, nor one read off it */
  {
    uint32_t sig_code = 0;
    if (tmt_runner_interrupted(&sig_code)) {
      stats->interrupted = true;
      stats->interrupted_code = sig_code;
      for (size_t j = 0; j < mutants->count; j++) {
        /* also what was read off the interrupted baseline (a margin collapsed over its copies) */
        if (mutants->items[j].verdict != TMT_V_IGNORED) {
          mutants->items[j].verdict = TMT_V_UNEVALUATED;
          mutants->items[j].evidence[0] = '\0';
          mutants->items[j].detail[0] = '\0';
        }
      }
      compute_stats(mutants, stats);
      trace_summary_free(&base_ts);
      sb_free(&formatted_tf_cmd);
      free(tf_cov);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return (int)TmtCTypes_compute_exit_code(sig_code, false, stats->incomplete, 0, false, false);
    }
  }
  const char *sanitizer_limit_source = cfg->sanitizer_baseline_timeout_source;
  double sanitizer_baseline_limit = sanitizer_limit_source ? cfg->sanitizer_baseline_timeout_sec : cfg->baseline_timeout_sec;
  /* The build and the tests may have linked two of the files to write into one */
  char oerr[sizeof(stats->baseline_error)] = "cannot resolve output path for replay";
  if (tmt_config_check_outputs(cfg, oerr, sizeof(oerr)) != 0 ||
      ((cfg->checkpoint_path[0] || cfg->clone_include_count) && !resolve_replay_outputs(&eff_cfg, workdir, resolved))) {
    stats->baseline_failed = true;
    snprintf(stats->baseline_error, sizeof(stats->baseline_error), "since the build: %s", oerr);
    trace_summary_free(&base_ts);
    sb_free(&formatted_tf_cmd);
    free(tf_cov);
    tmt_site_list_free(&sites);
    if (temp_workdir) rm_rf_dir(workdir);
    return 1;
  }
  if (cfg->checkpoint_path[0]) {
    char proj_digest[65];
    char failed[PATH_MAX] = "";
    bool complete = compute_project_content_digest(cfg, abs_proj, workdir, build_id, proj_digest, failed);
    const char *reason = complete ? "incomplete fingerprint" :
        (path_matches_output_cfg(cfg, abs_proj) ? "output or work directory covers project" : "incomplete project scan");
    tmt_strbuf fp_in;
    sb_init(&fp_in);
    if (sb_appendf(&fp_in, "inputs=3|v=%s|abi=%u|proj=%s|%zu:%s|%zu:%s|%zu:%s|%zu:%s|%d|%d|%d|%d|%d|%d|%d|%d|to=%.6g|bto=%.6g|blto=%.6g|kg=%.6g|%s",
               TMT_VERSION, TMT_RT_ABI_VERSION, proj_digest,
               strlen(cfg->build_cmd), cfg->build_cmd, strlen(cfg->test_cmd), cfg->test_cmd,
               strlen(cfg->test_file_cmd), cfg->test_file_cmd, strlen(cfg->test_files_glob[0]), cfg->test_files_glob[0],
               use_test_files ? 1 : 0, cfg->profile, cfg->timeout_as_killed ? 1 : 0,
               cfg->deterministic ? 1 : 0, cfg->verify_survivors ? 1 : 0,
               cfg->verify_unreached ? 1 : 0, cfg->network_none ? 1 : 0,
               any_fork_incomplete ? 1 : 0,
               cfg->timeout_sec, cfg->baseline_timeout_sec, cfg->build_timeout_sec,
               cfg->kill_grace_sec, cfg->since_rev)) complete = false;
    /* A test may behave differently with a TMPDIR of its own */
    if (sb_appendf(&fp_in, "|TD%d", cfg->shared_tmpdir ? 1 : 0)) complete = false;
    for (int i = 1; i < cfg->test_files_count; i++) {
      const char *pat = cfg->test_files_glob[i];
      if (sb_appendf(&fp_in, "|TG%zu:%s", strlen(pat), pat)) complete = false;
    }
    if (!append_test_env_fingerprint(&fp_in)) complete = false;
    if (complete && !append_external_includes_fingerprint(workdir, build_id, abs_proj, mutants, is_source_only, compile_key, failed, &fp_in)) {
      complete = false;
      reason = "incomplete compiler records or headers (check the file and rebuild)";
    }
    if (is_source_only && sb_append_str(&fp_in, "|SO1")) complete = false;
    if (cfg->has_test_killed_exit) {
      if (sb_appendf(&fp_in, "|TKE:%016" PRIx64 ":%016" PRIx64,
                     cfg->test_killed_exit_mask[0], cfg->test_killed_exit_mask[1])) complete = false;
    }
    if (cfg->has_test_error_exit) {
      if (sb_appendf(&fp_in, "|TEE:%016" PRIx64 ":%016" PRIx64,
                     cfg->test_error_exit_mask[0], cfg->test_error_exit_mask[1])) complete = false;
    }
    /* The files in a source replay copy can decide whether it builds */
    if (complete && !append_clone_inputs(cfg, abs_proj, workdir, &fp_in, failed)) {
      complete = false;
      reason = "incomplete --clone-include scan";
    }
    for (int ci = 0; ci < cfg->clone_exclude_count; ci++) {
      /* Length-prefixed: an exclusion may itself contain "|CX:" */
      if (sb_appendf(&fp_in, "|CX%zu:%s", strlen(cfg->clone_excludes[ci]), cfg->clone_excludes[ci])) complete = false;
    }
    char work_excl[TMT_CLONE_EXCLUDE_LEN];
    if (tmt_source_replay_workdir_exclusion(cfg, abs_proj, workdir, work_excl, sizeof(work_excl))) {
      if (sb_appendf(&fp_in, "|WX%zu:%s", strlen(work_excl), work_excl)) complete = false;
    }
    /* Sanitizer kills are kept in the checkpoint: they hold only for the same sanitizer build */
    if (cfg->sanitizer_build_cmd[0]) {
      if (sb_appendf(&fp_in, "|SBL%.6g|SJ%d|SS%d", sanitizer_baseline_limit, cfg->sanitizer_jobs, cfg->sanitizer_scope)) complete = false;
      const char *stest = cfg->sanitizer_test_cmd[0] ? cfg->sanitizer_test_cmd : cfg->test_cmd;
      if (sb_appendf(&fp_in, "|SB%zu:%s|ST%zu:%s", strlen(cfg->sanitizer_build_cmd), cfg->sanitizer_build_cmd,
                     strlen(stest), stest)) complete = false;
    }
    for (size_t ti = 0; ti < tf_count; ti++) {
      if (sb_appendf(&fp_in, "|TF:%s:%d", tf_cov[ti].rel_path, tf_cov[ti].has_missing_fork_done ? 1 : 0)) complete = false;
    }
    for (size_t i = 0; i < mutants->count; i++) {
      /* Whether tmt:ignore covers it: a verdict saved before the directive changed must not return */
      if (sb_appendf(&fp_in, "|%s:%u:%c%s", mutants->items[i].id, mutants->items[i].line,
                     mutants->items[i].probe_eligible ? 'p' : 's',
                     mutants->items[i].verdict == TMT_V_IGNORED ? "i" : "")) complete = false;
    }
    if (tmt_runner_interrupted(NULL) || !compile_key[0]) complete = false;
    if (complete) tmt_sha256_hex((const uint8_t *)fp_in.data, fp_in.len, ckpt_fp);
    else if (!tmt_runner_interrupted(NULL)) {
      char clean[PATH_MAX];
      tmt_sanitize_terminal(failed[0] ? failed : abs_proj, clean, sizeof(clean));
      fprintf(stderr, "[tmtc] %s: %s; checkpoint reuse disabled for this run\n", reason, clean);
    }
    sb_free(&fp_in);

    /* Keep a separate lock across load, all worker appends and the entire audit.
       The per-append fcntl lock cannot span arbitrary opens and closes of the checkpoint. */
    if (complete) *checkpoint_lock = take_tree_lock(cfg->checkpoint_path, NULL, g_checkpoint_lock_path);
    if (complete && (*checkpoint_lock < 0 || tmt_checkpoint_load(cfg->checkpoint_path, ckpt_fp, mutants, cfg->checkpoint_reset_on_mismatch) != 0)) {
      uint32_t sig_code = 0;
      if (tmt_runner_interrupted(&sig_code)) {
        /* Stopped by a signal while waiting to reset it: an interrupted run, not a mismatch */
        stats->interrupted = true;
        stats->interrupted_code = sig_code;
        for (size_t j = 0; j < mutants->count; j++) {
          if (mutants->items[j].verdict == 0) mutants->items[j].verdict = TMT_V_UNEVALUATED;
        }
        compute_stats(mutants, stats);
        trace_summary_free(&base_ts);
        sb_free(&formatted_tf_cmd);
        free(tf_cov);
        tmt_site_list_free(&sites);
        if (temp_workdir) rm_rf_dir(workdir);
        return (int)TmtCTypes_compute_exit_code(sig_code, false, stats->incomplete, 0, false, false);
      }
      stats->baseline_failed = true;
      if (*checkpoint_lock < 0) {
        snprintf(stats->baseline_error, sizeof(stats->baseline_error), "checkpoint '%s' %s", cfg->checkpoint_path,
                 *checkpoint_lock == -1 ? "is in use by another run" : "could not be locked");
      } else snprintf(stats->baseline_error, sizeof(stats->baseline_error),
               "checkpoint '%s' fingerprint mismatch (use --checkpoint-reset-on-mismatch to reset); sources, commands, "
               "options, headers and environment variables count", cfg->checkpoint_path);
      trace_summary_free(&base_ts);
      sb_free(&formatted_tf_cmd);
      free(tf_cov);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
  }

  double mutant_timeout = replay_timeout(cfg->timeout_sec, stats->baseline_sec);
  double sanitizer_replay_timeout = 0.0;

  /* The baseline build and test have written every output the replays will clone */
  tmt_source_replay_outputs_built();

  /* Survivors are re-run with the sanitizer build and test commands, in build copies like source
     mutants */
  tmt_config *sanitizer_cfg = NULL;
  if (cfg->sanitizer_build_cmd[0] && !cfg->report_only) {
    sanitizer_cfg = (tmt_config *)malloc(sizeof(*sanitizer_cfg));
    if (!sanitizer_cfg) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory");
      trace_summary_free(&base_ts);
      sb_free(&formatted_tf_cmd);
      free(tf_cov);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
    *sanitizer_cfg = *cfg;
    memcpy(sanitizer_cfg->build_cmd, cfg->sanitizer_build_cmd, sizeof(cfg->sanitizer_build_cmd));
    if (cfg->sanitizer_test_cmd[0]) {
      memcpy(sanitizer_cfg->test_cmd, cfg->sanitizer_test_cmd, sizeof(sanitizer_cfg->test_cmd));
    }
    /* A sanitizer report is a failure; a slow sanitizer test is not */
    sanitizer_cfg->timeout_as_killed = false;
  }

  const char *snapshot = NULL;
  if (!cfg->report_only && (any_source_replay_needed || cfg->audit_count > 0 || skip_proj_baseline || sanitizer_cfg || cfg->proof_cmd[0]))
    snapshot = tmt_source_replay_take_snapshot(cfg, abs_proj, workdir);
  if (!cfg->report_only) hash_mutant_sources(mutants, snapshot, is_source_only);

  if (cfg->skip_killed_from[0] && !cfg->report_only) {
    int reused = tmt_prior_kills(cfg->skip_killed_from, prior_report, mutants, stats->baseline_error, sizeof(stats->baseline_error));
    if (reused < 0) {
      tmt_source_replay_drop_snapshot();
      free(sanitizer_cfg);
      stats->baseline_failed = true;
      trace_summary_free(&base_ts);
      sb_free(&formatted_tf_cmd);
      free(tf_cov);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
    stats->avoided_replays += (uint32_t)reused;
    if (!cfg->quiet) fprintf(stderr, "[tmtc] --skip-killed-from: reused %d kills\n", reused);
  }

  /* The baseline ran in the project itself. With paths left out of the build copies, check that
     the unmutated project still builds and passes there before blaming any mutant. With a
     sanitizer build, check that the unmutated project passes in it before survivors are re-run
     there, so a failure in it can only come from the mutant. That holds on a resumed run too, whose
     survivors come from the checkpoint. */
  /* Each check touches the sources its own replays rewrite, so an incremental build recompiles
     them in the check too, and no other source */
  copy_ctx cctx = {cfg, abs_proj, workdir, is_source_only};
  copy_ctx sctx = {sanitizer_cfg, abs_proj, workdir, is_source_only};
  size_t ncopy = 0, nsan = 0;
  const char **copy_touch = NULL, **san_touch = NULL;
  bool want_copy = !cfg->report_only;
  bool copies_fail = false; /* no verdict from a build copy counts */
  if (want_copy) copy_touch = touch_list(mutants, &ncopy, keep_copy, &cctx);
  if (sanitizer_cfg) san_touch = touch_list(mutants, &nsan, keep_sanitizer, &sctx);
  /* Without its list a check cannot run, and a failure of the copy itself would be blamed on mutants */
  bool touch_oom = (want_copy && !copy_touch) || (sanitizer_cfg && !san_touch);
  tmt_copy_failure copy_failure = {0};
  bool check_copy = ncopy > 0 || skip_proj_baseline;
  bool check_sanitizer = nsan > 0;
  if (!check_copy && !check_sanitizer && !touch_oom) {
    free(copy_touch);
    free(san_touch);
  } else {
    int copy_rc = -1;
    if (touch_oom) {
      snprintf(stats->baseline_error, sizeof(stats->baseline_error),
               "out of memory listing the sources to check in a build copy");
    } else if (check_copy) {
      bool use_baseline_limit = skip_proj_baseline && cfg->timeout_sec <= 0;
      double copy_limit = use_baseline_limit ? cfg->baseline_timeout_sec : mutant_timeout;
      const char *copy_flag = use_baseline_limit ? "--baseline-timeout" : "--timeout";
      double copy_test_sec = 0.0;
      size_t log_len = 0;
      char *log = cfg->outputs_log[0] ? tmt_read_file(cfg->outputs_log, &log_len) : NULL;
      size_t standing = count_standing_outputs(log, NULL);
      print_copy_check(cfg, "source");
      copy_rc = tmt_source_replay_check_copy(cfg, abs_proj, workdir, copy_limit, copy_flag, &copy_failure,
                                             ncopy > 0 ? copy_touch : NULL, ncopy,
                                             false, &copy_test_sec, NULL, 0, stats->baseline_error, sizeof(stats->baseline_error));
      const char *overwritten = NULL;
      if (copy_rc == 0 && count_standing_outputs(log, &overwritten) < standing) {
        /* Not by the compiler, whose outputs are checked: ar, ld, a script */
        char clean[300];
        tmt_sanitize_terminal(overwritten ? overwritten : "?", clean, sizeof(clean));
        snprintf(stats->baseline_error, sizeof(stats->baseline_error),
                 "the build in a build copy writes to the project itself (%s changed): name outputs relative to the project", clean);
        copy_rc = -1;
      }
      free(log);
      if (copy_rc == 0 && skip_proj_baseline) {
        stats->baseline_sec = copy_test_sec;
        mutant_timeout = replay_timeout(cfg->timeout_sec, stats->baseline_sec);
      }
    } else {
      copy_rc = 0;
    }
    if (copy_rc == 0 && check_sanitizer) {
      if (!cfg->quiet) {
        fprintf(stderr, "[tmtc] sanitizer baseline test limit: %g s (%s)%s\n", sanitizer_baseline_limit,
                sanitizer_limit_source ? sanitizer_limit_source : cfg->baseline_timeout_source,
                sanitizer_baseline_limit == 0 ? " (unlimited)" : "");
      }
      double test_sec = 0;
      print_copy_check(sanitizer_cfg, "sanitizer");
      copy_rc = tmt_source_replay_check_copy(sanitizer_cfg, abs_proj, workdir, sanitizer_baseline_limit,
                                             "--sanitizer-baseline-timeout", NULL, san_touch, nsan, true,
                                             &test_sec, stats->sanitizer_baseline_log, sizeof(stats->sanitizer_baseline_log),
                                             stats->baseline_error, sizeof(stats->baseline_error));
      if (copy_rc == 0) {
        sanitizer_replay_timeout = cfg->timeout_sec > 0 ? 3.0 * mutant_timeout : replay_timeout(0, test_sec);
        if (!cfg->quiet) {
          fprintf(stderr, "[tmtc] sanitizer survivor test limit: %.3f s (%s; sanitizer baseline test %.3f s)\n",
                  sanitizer_replay_timeout, cfg->timeout_sec > 0 ? "explicit mutant timeout x 3" : "adaptive",
                  test_sec);
        }
      }
    }
    if (copy_rc != 0 && check_copy && !check_sanitizer && !touch_oom && cfg->clone_exclude_count == 0 &&
        cfg->clone_include_count == 0 &&
        !tmt_runner_interrupted(NULL)) {
      /* The probes do not depend on copies: they are judged, and the run ends incomplete */
      copies_fail = true;
      copy_rc = 0;
      snprintf(stats->incomplete_reason, sizeof(stats->incomplete_reason), "%s", stats->baseline_error);
      stats->baseline_error[0] = '\0';
      char clean[sizeof(stats->incomplete_reason)];
      tmt_sanitize_terminal(stats->incomplete_reason, clean, sizeof(clean));
      fprintf(stderr, "targeted-mutation-c: error: %s\n", clean);
      refuse_copies(mutants, &cctx, copy_failure.timed_out,
                    copy_failure.detail[0] ? copy_failure.detail : stats->incomplete_reason);
    }
    free(copy_touch);
    free(san_touch);
    if (copy_rc != 0) {
      tmt_source_replay_drop_snapshot();
      uint32_t sig_code = 0;
      int exit_code = 1;
      if (tmt_runner_interrupted(&sig_code)) {
        /* Stopped by a signal while checking the copy: an interrupted run, not a failed one */
        stats->baseline_error[0] = '\0';
        stats->interrupted = true;
        stats->interrupted_code = sig_code;
        for (size_t j = 0; j < mutants->count; j++) {
          if (mutants->items[j].verdict == 0) mutants->items[j].verdict = TMT_V_UNEVALUATED;
        }
        compute_stats(mutants, stats);
        exit_code = (int)TmtCTypes_compute_exit_code(sig_code, false, stats->incomplete, 0, false, false);
      } else {
        stats->baseline_failed = true;
      }
      free(sanitizer_cfg);
      trace_summary_free(&base_ts);
      sb_free(&formatted_tf_cmd);
      free(tf_cov);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return exit_code;
    }
  }

  if (cfg->progress && !cfg->quiet && !cfg->report_only) {
    fprintf(stderr, "[tmtc] full test limit %.3fs%s\n", mutant_timeout,
            use_test_files && cfg->timeout_sec <= 0 ? " (probe limits use each file separately)" : "");
  }
  /* Notify when a slow baseline (>60s) determines timeout defaults */
  if (!cfg->quiet && !cfg->report_only && stats->baseline_sec > 60.0) {
    char slow_note[320];
    tmt_format_slow_baseline_note(cfg, stats->baseline_sec, mutant_timeout, slow_note, sizeof(slow_note));
    if (slow_note[0]) fprintf(stderr, "%s\n", slow_note);
  }

  /* 5. Evaluate mutants via parallel worker pool (-j N) */
  if (!cfg->report_only && mutants->count > 0) {
    /* F*-verified exact equivalence reuse (--deterministic && !verify_survivors):
       for constant integer comparisons, one INT_THRESHOLD (+/-1) is mathematically
       identical on every input to the site's CMP_BOUNDARY flip. */
    int *equiv_rep = NULL;
    if (cfg->deterministic && !cfg->verify_survivors && !is_source_only &&
        tmt_baseline_shortcuts_allowed(false, any_fork_incomplete)) {
      equiv_rep = (int *)malloc(mutants->count * sizeof(int));
      int *boundary_by_site = (int *)malloc(TMT_RT_MAX_SITES * sizeof(int));
      if (equiv_rep && boundary_by_site) {
        for (size_t j = 0; j < mutants->count; j++) equiv_rep[j] = -1;
        for (size_t s = 0; s < TMT_RT_MAX_SITES; s++) boundary_by_site[s] = -1;
        for (size_t j = 0; j < mutants->count; j++) {
          const tmt_mutant *rm = &mutants->items[j];
          if (strcmp(rm->evidence, "prior-report") && rm->rule == TMT_RULE_CMP_BOUNDARY && rm->probe_eligible && rm->site_id < TMT_RT_MAX_SITES) {
            boundary_by_site[rm->site_id] = (int)j;
          }
        }
        for (size_t j = 0; j < mutants->count; j++) {
          const tmt_mutant *m = &mutants->items[j];
          if (m->verdict != 0 || !m->probe_eligible || m->rule != TMT_RULE_INT_THRESHOLD) continue;
          if (m->dom < TMT_DOM_I32 || m->dom > TMT_DOM_U64) continue;
          if (m->site_id >= TMT_RT_MAX_SITES) continue;
          int ridx = boundary_by_site[m->site_id];
          if (ridx < 0) continue;
          const tmt_mutant *rm = &mutants->items[(size_t)ridx];
          if (rm->orig_op != m->orig_op || rm->dom != m->dom) continue;
          const tmt_rt_slot *bs = &base_ts.slots[m->site_id];
          if (!bs->reached || !bs->rhs_const) continue;
          uint64_t lo_b = 0, hi_b = UINT64_MAX;
          if (m->dom == TMT_DOM_U32) { lo_b = 0; hi_b = UINT32_MAX; }
          else if (m->dom == TMT_DOM_I32) { lo_b = TmtCInterval_i32_min_rank; hi_b = TmtCInterval_i32_max_rank; }
          uint64_t param_rank = (m->dom == TMT_DOM_I32 || m->dom == TMT_DOM_I64)
                                ? tmt_rt_rank_i64((int64_t)m->param_u64) : m->param_u64;
          if (TmtCInterval_is_equiv_threshold_to_boundary_u64(m->orig_op, bs->last_rhs, param_rank, lo_b, hi_b)) {
            equiv_rep[j] = ridx;
          }
        }
      } else {
        free(equiv_rep);
        equiv_rep = NULL;
      }
      free(boundary_by_site);
    }

    worker_pool wp;
    memset(&wp, 0, sizeof(wp));
    wp.cfg = cfg;
    wp.abs_proj = abs_proj;
    wp.workdir = workdir;
    wp.ckpt_fp = ckpt_fp;
    wp.manifest_bid = manifest_bid;
    wp.mutant_timeout = mutant_timeout;
    wp.base_ts = &base_ts;
    wp.equiv_rep = equiv_rep;
    wp.test_files = tf_cov;
    wp.test_file_count = tf_count;
    wp.formatted_test_file_cmd = formatted_tf_cmd.data;
    wp.mutants = mutants;
    wp.stats = stats;
    wp.killers = (uint32_t *)calloc(mutants->count, sizeof(*wp.killers));
    if (!wp.killers) {
      stats->baseline_failed = true;
      snprintf(stats->baseline_error, sizeof(stats->baseline_error), "out of memory tracking kills for confirmation");
      free(equiv_rep);
      tmt_source_replay_drop_snapshot();
      free(sanitizer_cfg);
      trace_summary_free(&base_ts);
      sb_free(&formatted_tf_cmd);
      free(tf_cov);
      tmt_site_list_free(&sites);
      if (temp_workdir) rm_rf_dir(workdir);
      return 1;
    }
    wp.progress_label = "progress";
    pthread_mutex_init(&wp.mu, NULL);
    wp_init_progress_cond(&wp.progress_cond, &wp.progress_cond_monotonic);

    int njobs = cfg->jobs;
    if (njobs < 1) njobs = 1;
    if (njobs > 32) njobs = 32;
    if ((size_t)njobs > mutants->count) njobs = (int)mutants->count;

    size_t pending_source = 0, pending_probe = 0;
    for (size_t j = 0; j < mutants->count; j++) {
      const tmt_mutant *m = &mutants->items[j];
      if (m->verdict != 0) continue;
      if (equiv_rep && equiv_rep[j] >= 0) continue;
      if (!m->probe_eligible || is_source_only || m->rule == TMT_RULE_PR_REVERT) pending_source++;
      else pending_probe++;
    }
    /* A concurrent command can remove a temporary object while another worker copies
       the project. The shared directory can also hold inputs, so keep it in the copy. */
    if (pending_source && njobs > 1 && tmt_runner_shared_tmpdir_in_project(abs_proj)) {
      njobs = 1;
      if (!cfg->quiet) fprintf(stderr, "[tmtc] using one worker for source replays because shared TMPDIR is inside the project\n");
    }
    size_t pending_total = pending_source + pending_probe;
    double eval_start = tmt_now_sec();
    if (pending_total > 0) stats->setup_sec = eval_start - t_start; /* 0: none runs (a resumed checkpoint) */
    wp.progress_start_sec = eval_start;
    wp.progress_last_sec = eval_start;
    wp.progress_interval_sec = tmt_progress_resolve_interval_sec(
        getenv("TMT_PROGRESS_INTERVAL_SEC"), cfg->progress);
    wp.progress_total = pending_total;
    wp.source_total = pending_source;
    wp.jobs = njobs;
    wp.progress_is_tty = (isatty(STDERR_FILENO) != 0);
    if (pending_total > 0 && !cfg->quiet && (pending_source > 0 || cfg->progress)) {
      if (pending_source > 0) {
        fprintf(stderr,
                "[tmtc] evaluating %zu mutant(s) (%zu source-replay, %zu probe, jobs=%d, baseline build=%.2fs, test=%.2fs, baseline may be incremental, source ETA pending measurements)...\n",
                pending_total, pending_source, pending_probe, njobs,
                stats->baseline_build_sec, stats->baseline_sec);
      } else {
        char eta_buf[64];
        format_duration_eta((double)pending_probe * stats->baseline_sec / njobs, eta_buf, sizeof(eta_buf));
        fprintf(stderr,
                "[tmtc] evaluating %zu mutant(s) (%zu probe, jobs=%d, baseline build=%.2fs, test=%.2fs, est. ~%s)...\n",
                pending_total, pending_probe, njobs,
                stats->baseline_build_sec, stats->baseline_sec, eta_buf);
      }
    }

    pthread_t prog_tid;
    bool prog_started = false;
    if (!cfg->quiet && wp.progress_total > 0 && wp.progress_interval_sec > 0.0) {
      if (pthread_create(&prog_tid, NULL, progress_monitor_fn, &wp) == 0) {
        prog_started = true;
      }
    }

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

    if (prog_started) {
      pthread_mutex_lock(&wp.mu);
      wp.progress_stop = true;
      pthread_cond_signal(&wp.progress_cond);
      pthread_mutex_unlock(&wp.mu);
      pthread_join(prog_tid, NULL);
    }
    pthread_cond_destroy(&wp.progress_cond);
    pthread_mutex_destroy(&wp.mu);

    if (njobs > 1 && !stats->interrupted) recheck_parallel_kills(&wp, njobs, tests_write);

    /* Propagate F*-verified equivalent representative verdicts (only for semantic outcomes;
       if representative suffered an operational failure like timeout/error/unstable, evaluate independently) */
    bool need_fallback_pass = false;
    if (equiv_rep && !stats->interrupted) {
      for (size_t j = 0; j < mutants->count; j++) {
        if (equiv_rep[j] < 0 || (size_t)equiv_rep[j] == j) continue;
        tmt_mutant *m = &mutants->items[j];
        if (m->verdict != 0) continue;
        const tmt_mutant *rep = &mutants->items[(size_t)equiv_rep[j]];
        if (rep->verdict == TMT_V_KILLED || rep->verdict == TMT_V_INPUT_GAP ||
            rep->verdict == TMT_V_ASSERTION_GAP || rep->verdict == TMT_V_PROBED_SURVIVOR ||
            rep->verdict == TMT_V_UNREACHED) {
          m->verdict = rep->verdict;
          if (strcmp(rep->evidence, "timeout-killed") == 0) {
            snprintf(m->evidence, sizeof(m->evidence), "timeout-killed");
            if (rep->timeout_evidence[0]) memcpy(m->timeout_evidence, rep->timeout_evidence, sizeof(m->timeout_evidence));
          } else {
            snprintf(m->evidence, sizeof(m->evidence), "observed");
          }
          if (rep->killed_by[0]) memcpy(m->killed_by, rep->killed_by, sizeof(m->killed_by));
          if (rep->witness[0] && !m->witness[0]) memcpy(m->witness, rep->witness, sizeof(m->witness));
          if (wp.killers) wp.killers[j] = wp.killers[(size_t)equiv_rep[j]];
          stats->avoided_replays++;
          save_verdict(&wp, j);
        } else {
          need_fallback_pass = true;
        }
      }
    }
    free(equiv_rep);
    if (need_fallback_pass && !stats->interrupted) {
      wp.equiv_rep = NULL;
      run_serial_pass(&wp, "fallback-progress");
    }
    /* Not when the unmutated tests ran in a build copy alone (--source-only with --clone-exclude): the
       project may not even pass them */
    if (!stats->interrupted && !skip_proj_baseline) check_after_kills(&wp, stats);
    else if (!stats->interrupted && wp.killers) confirm_kills_of(&wp, 1); /* build copies run --test-cmd only */
    free(wp.killers);

    if (stats->interrupted) {
      for (size_t j = 0; j < mutants->count; j++) {
        if (mutants->items[j].verdict == 0) mutants->items[j].verdict = TMT_V_UNEVALUATED;
      }
    }
  }

  bool io_error = false;
  /* 5b. --audit N: cross-check up to N probe-evaluated mutants against isolated source rebuild */
  if (cfg->audit_count > 0 && cfg->test_cmd[0] && !stats->interrupted && !cfg->report_only && !copies_fail) {
    int audited = 0;
    for (size_t i = 0; i < mutants->count && audited < cfg->audit_count; i++) {
      uint32_t sig_code = 0;
      if (tmt_runner_interrupted(&sig_code)) {
        stats->interrupted = true;
        stats->interrupted_code = sig_code;
        break;
      }
      tmt_mutant *m = &mutants->items[i];
      /* A sanitizer kill (restored from a checkpoint) has no probe verdict to cross-check */
      if (!audit_may_rebuild(cfg, abs_proj, workdir, m) || m->verdict == 0) continue;
      bool probe_killed = (m->verdict == TMT_V_KILLED);
      bool probe_survived = !probe_killed;
      /* A comparison-margin mutant is rebuilt in the form that does what the probe does (a raw
         n + 1 wraps where the probe keeps the original result), as for the sanitizer re-run; one
         with no such form, or over several lines, has no rebuild to compare */
      const tmt_mutant *rebuilt = m;
      tmt_mutant formed;
      if (m->rule == TMT_RULE_CMP_MARGIN) {
        char form[sizeof(formed.replacement)];
        if (tmt_margin_source_form(m, form, sizeof(form)) != 0 || source_span_has_break(abs_proj, m)) continue;
        formed = *m;
        memcpy(formed.replacement, form, sizeof(formed.replacement));
        rebuilt = &formed;
      }

      /* Persist the pending state before starting the audit. If the audit is
         interrupted or its final append fails, the old verdict stays invalid. */
      if (ckpt_fp[0]) {
        tmt_mutant pending = { .verdict = TMT_V_UNEVALUATED };
        memcpy(pending.id, m->id, sizeof(pending.id));
        if (tmt_checkpoint_append(cfg->checkpoint_path, ckpt_fp, &pending)) {
          fprintf(stderr, "targeted-mutation-c: could not invalidate checkpoint before audit of %s; "
                          "old verdicts may remain, discard the checkpoint before resuming\n", m->id);
          m->verdict = TMT_V_ERROR;
          snprintf(m->detail, sizeof(m->detail), "could not invalidate checkpoint before audit");
          io_error = true;
          if (tmt_runner_interrupted(&sig_code)) {
            stats->interrupted = true;
            stats->interrupted_code = sig_code;
          }
          break;
        }
      }
      uint32_t sv = TMT_V_ERROR;
      char sev[32] = {0}, sdet[256] = {0};
      tmt_source_replay_mutant(cfg, abs_proj, workdir, 100000 + i, mutant_timeout, rebuilt, &sv, sev, sdet, NULL, NULL, NULL);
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
      record_checkpoint(cfg->checkpoint_path, ckpt_fp, m);
    }
  }

  /* 5c. Re-run survivors with the sanitizer build: an out-of-bounds access or undefined behaviour
     the tests do not check still fails there */
  /* setup_sec is set when the mutants start (0: they did not) */
  stats->mutants_sec = stats->setup_sec > 0 ? tmt_now_sec() - t_start - stats->setup_sec : 0;
  if (sanitizer_cfg && !stats->interrupted && !io_error) {
    double san_start = tmt_now_sec();
    run_sanitizer_replays(sanitizer_cfg, abs_proj, workdir, mutants, sanitizer_replay_timeout, ckpt_fp, stats);
    stats->sanitizer_sec = tmt_now_sec() - san_start;
    if (!cfg->quiet) {
      fprintf(stderr,
              "[tmtc] sanitizer replays: %.1fs, %u killed / %u re-run (%u out-of-bounds suspect / %u survivors, scope=%s)\n",
              stats->sanitizer_sec, stats->sanitizer_kills, stats->sanitizer_replays,
              stats->sanitizer_oob_suspects, stats->sanitizer_candidates,
              cfg->sanitizer_scope == TMT_SAN_SCOPE_ALL ? "all" : "oob-suspect");
    }
  }
  free(sanitizer_cfg);
  if (cfg->proof_cmd[0] && !cfg->report_only && !stats->interrupted && !io_error) {
    double start = tmt_now_sec();
    run_proofs(cfg, abs_proj, workdir, mutants, stats);
    stats->proof_sec = tmt_now_sec() - start;
  }
  tmt_source_replay_drop_snapshot();
  mark_out_of_bounds_suspects(abs_proj, mutants);

  /* 6. Apply baseline suppression if configured */
  if (!stats->baseline_failed && cfg->baseline_path[0]) {
    char berr[256];
    if (tmt_baseline_apply(cfg->baseline_path, mutants, berr, sizeof(berr)) != 0) {
      fprintf(stderr, "targeted-mutation-c: %s\n", berr);
      io_error = true;
    }
  }

  if (cfg->report_only) {
    stats->diagnostic_complete = true;
    for (size_t i = 0; i < mutants->count; i++) {
      if (mutants->items[i].verdict == 0) mutants->items[i].verdict = TMT_V_UNEVALUATED;
    }
  }
  compute_stats(mutants, stats);
  if (!cfg->report_only && !stats->interrupted) note_inconclusive(cfg, mutants, copies_fail, stats);
  stats->incomplete_selection = cfg->candidates_selected && stats->incomplete > 0;
  stats->total_sec = tmt_now_sec() - t_start;
  if (stats->setup_sec == 0) stats->setup_sec = stats->total_sec - stats->sanitizer_sec - stats->proof_sec;

  /* A signal that came after the mutants (the wrapper then reports the run interrupted) */
  uint32_t late_sig = 0;
  if (cfg->write_baseline_path[0] && tmt_runner_interrupted(&late_sig)) {
    fprintf(stderr, "targeted-mutation-c: the baseline is not written: the run was interrupted\n");
  } else if (!stats->baseline_failed && !io_error && cfg->write_baseline_path[0] && !(cfg->fail_on_parse_error && stats->scan.parse_errors)) {
    char berr[sizeof(stats->baseline_error)];
    if (tmt_config_check_outputs(cfg, berr, sizeof(berr)) != 0 ||
        tmt_baseline_write(cfg->write_baseline_path, mutants, cfg->replace_baseline, stats, berr, sizeof(berr)) != 0) {
      fprintf(stderr, "targeted-mutation-c: %s\n", berr);
      io_error = true;
    }
  }

  /* --report-only judges no mutant: what the baseline reached is its evidence */
  bool any_reached = stats->reached_evidence > 0;
  for (size_t i = 0; cfg->report_only && !any_reached && i < mutants->count; i++) {
    any_reached = mutant_baseline_reached(&mutants->items[i], &base_ts);
  }
  trace_summary_free(&base_ts);
  sb_free(&formatted_tf_cmd);
  free(tf_cov);
  tmt_site_list_free(&sites);
  if (temp_workdir) rm_rf_dir(workdir);

  bool empty_or_gate = (cfg->fail_on_empty && stats->total_mutants == 0) || (cfg->require_reached && !any_reached);
  double denom = (double)(stats->killed + stats->survived);
  bool below_min = (!cfg->report_only && cfg->min_score >= 0.0 &&
                    ((denom > 0.0 && (100.0 * (double)stats->killed / denom) < cfg->min_score) ||
                     (denom == 0.0 && stats->unreached > 0 && cfg->min_score > 0.0)));

  return (int)TmtCTypes_compute_exit_code(
    stats->interrupted ? stats->interrupted_code : 0u,
    stats->baseline_failed || io_error,
    stats->incomplete,
    TmtCTypes_gate_gaps(cfg->fail_on_gaps && !cfg->report_only, stats->reported_gaps),
    below_min,
    empty_or_gate);
}
