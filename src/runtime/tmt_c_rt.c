#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif

#include "tmt_c_rt.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define TMT_MODE_CONTROL  0u
#define TMT_MODE_BASELINE 1u
#define TMT_MODE_REPLAY   2u
#define TMT_MODE_INVALID  3u

typedef struct tmt_rt_state_s {
  pthread_mutex_t mu;
  /* Written once under mu by tmt_rt_register_build; read lock-free by replay probes of other
     threads (a module can register while they run), so it must be atomic */
  _Atomic uint64_t build_id;
  uint32_t expected_sites;
  uint32_t load_seq;
  uint32_t max_touched_site; /* 1 + max site_id written in slots[] */
  pid_t owner_pid;
  uint64_t overflow_sites;
  _Atomic uint64_t reentrant_skipped;
  _Atomic uint8_t target_flags_fast; /* bit 0=reached, bit 1=diverged, bit 2=overflow */
  _Atomic uint8_t post_flush_obs;
  uint8_t start_failed;
  uint8_t flushed;
  uint8_t reached_emitted;
  uint8_t diverged_emitted;
  uint8_t overflow_emitted;
  uint8_t is_fork_child;
  uint8_t start_emitted;
  int status_fd;
  dev_t status_dev;
  ino_t status_ino;
  char trace_dir[1024];
  char instance_id[128];
  tmt_rt_mutant_spec mutant;
  tmt_rt_slot slots[TMT_RT_MAX_SITES];
} tmt_rt_state;

static tmt_rt_state g_rt = {
  .mu = PTHREAD_MUTEX_INITIALIZER,
  .status_fd = -1
};

static pthread_once_t g_rt_once = PTHREAD_ONCE_INIT;
static _Atomic int g_rt_inited = 0;
static _Atomic uint8_t g_rt_mode = TMT_MODE_CONTROL;
static _Atomic uint32_t g_rt_active_site = TMT_RT_MAX_SITES;
static _Atomic uint8_t g_rt_flushed_atomic = 0;
static _Atomic uint8_t g_rt_fork_start_pending = 0;
static _Thread_local volatile sig_atomic_t tmt_rt_in_probe = 0;

/* Exported to instrumented TUs for Phase 2 inline fast gate (immutable after ctor) */
uint32_t tmt_rt_fast_active_site = TMT_RT_FAST_SLOWPATH;

/*
 * Lock-free atomic summary for baseline subsumption fast-path (TLA+ RuntimePublish.tla).
 * Allocated lazily ONLY in baseline mode (zero overhead in replay/control mode).
 * Flags bits: 1=rhs_init, 2=rhs_const_broken, 4=has_below, 8=has_eq, 16=has_above, 32=has_unordered.
 * Invariant: max_below / min_above / last_rhs are stored BEFORE publishing flags with release order.
 */
#define TMT_FO_RHS_INIT   1u
#define TMT_FO_RHS_BROKEN 2u
#define TMT_FO_HAS_BELOW  4u
#define TMT_FO_HAS_EQ     8u
#define TMT_FO_HAS_ABOVE  16u
#define TMT_FO_UNORDERED  32u

typedef struct tmt_fast_obs_s {
  _Atomic uint64_t max_below;
  _Atomic uint64_t min_above;
  _Atomic uint64_t last_rhs;
  _Atomic uint32_t flags;
} tmt_fast_obs;

static _Atomic(tmt_fast_obs *) g_fast_obs = NULL;

static inline bool fast_obs_u64_subsumed(uint32_t site_id, uint64_t lrank, uint64_t rrank) {
  if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) return false;
  if (__builtin_expect(atomic_load_explicit(&g_rt_flushed_atomic, memory_order_acquire) != 0, 0)) return false;
  if (__builtin_expect(atomic_load_explicit(&g_rt_fork_start_pending, memory_order_acquire) != 0, 0)) return false;
  tmt_fast_obs *arr = atomic_load_explicit(&g_fast_obs, memory_order_acquire);
  if (__builtin_expect(!arr, 0)) return false;
  tmt_fast_obs *fo = &arr[site_id];
  uint32_t fl = atomic_load_explicit(&fo->flags, memory_order_acquire);
  if (!(fl & TMT_FO_RHS_INIT)) return false;
  if (!(fl & TMT_FO_RHS_BROKEN)) {
    if (atomic_load_explicit(&fo->last_rhs, memory_order_relaxed) != rrank) return false;
  }
  if (lrank < rrank) {
    return (fl & TMT_FO_HAS_BELOW) && (lrank <= atomic_load_explicit(&fo->max_below, memory_order_relaxed));
  } else if (lrank == rrank) {
    return (fl & TMT_FO_HAS_EQ) != 0;
  } else {
    return (fl & TMT_FO_HAS_ABOVE) && (atomic_load_explicit(&fo->min_above, memory_order_relaxed) <= lrank);
  }
}

static inline void fast_obs_u64_publish_locked(uint32_t site_id, const tmt_rt_slot *s) {
  tmt_fast_obs *arr = atomic_load_explicit(&g_fast_obs, memory_order_relaxed);
  if (!arr || site_id >= TMT_RT_MAX_SITES) return;
  tmt_fast_obs *fo = &arr[site_id];
  /* TLA+ RuntimePublish: write payload values BEFORE publishing flags with release order */
  if (s->has_below) atomic_store_explicit(&fo->max_below, s->max_below, memory_order_relaxed);
  if (s->has_above) atomic_store_explicit(&fo->min_above, s->min_above, memory_order_relaxed);
  if (s->rhs_init) atomic_store_explicit(&fo->last_rhs, s->last_rhs, memory_order_relaxed);
  uint32_t fl = 0;
  if (s->rhs_init) fl |= TMT_FO_RHS_INIT;
  if (s->rhs_init && !s->rhs_const) fl |= TMT_FO_RHS_BROKEN;
  if (s->has_below) fl |= TMT_FO_HAS_BELOW;
  if (s->has_eq) fl |= TMT_FO_HAS_EQ;
  if (s->has_above) fl |= TMT_FO_HAS_ABOVE;
  atomic_store_explicit(&fo->flags, fl, memory_order_release);
}

static void tmt_rt_init_once(void);

static inline void tmt_rt_ensure_init(void) {
  if (__builtin_expect(atomic_load_explicit(&g_rt_inited, memory_order_acquire) == 0, 0)) {
    pthread_once(&g_rt_once, tmt_rt_init_once);
  }
}

static uint64_t fnv1a_update(uint64_t h, const void *data, size_t n) {
  const uint8_t *p = (const uint8_t *)data;
  for (size_t i = 0; i < n; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static int parse_dec_u32(const char *s, size_t len, uint32_t *out) {
  if (len == 0 || len > 10) return 0;
  uint64_t acc = 0;
  for (size_t i = 0; i < len; i++) {
    if (s[i] < '0' || s[i] > '9') return 0;
    acc = acc * 10ULL + (uint64_t)(s[i] - '0');
    if (acc > UINT32_MAX) return 0;
  }
  *out = (uint32_t)acc;
  return 1;
}

/*
 * Format: "<abi>:<build_id_hex>:<site_id>:<rule>:<op_or_mode>:<is_signed>:<param_hex>"
 * Returns 1 on valid active spec, 0 on empty/unset, -1 on invalid spec/ABI/rule.
 */
int tmt_rt_parse_mutant_spec(const char *env, tmt_rt_mutant_spec *out) {
  memset(out, 0, sizeof(*out));
  if (!env || !env[0]) return 0;

  const char *fields[7];
  size_t lens[7];
  const char *p = env;
  for (int i = 0; i < 7; i++) {
    fields[i] = p;
    const char *sep = (i < 6) ? strchr(p, ':') : NULL;
    if (i < 6) {
      if (!sep) { out->invalid = 1; return -1; }
      lens[i] = (size_t)(sep - p);
      p = sep + 1;
    } else {
      if (strchr(p, ':') != NULL) { out->invalid = 1; return -1; }
      lens[i] = strlen(p);
    }
  }

  uint32_t abi = 0, site_id = 0, rule = 0, op_or_mode = 0, is_signed = 0;
  uint64_t build_id = 0, param_u64 = 0;
  if (!parse_dec_u32(fields[0], lens[0], &abi) || abi != TMT_RT_ABI_VERSION) {
    out->invalid = 1;
    return -1;
  }
  if (!tmt_rt_parse_hex_u64((const uint8_t *)fields[1], (uint32_t)lens[1], &build_id)) {
    out->invalid = 1;
    return -1;
  }
  if (!parse_dec_u32(fields[2], lens[2], &site_id)) {
    out->invalid = 1;
    return -1;
  }
  if (!parse_dec_u32(fields[3], lens[3], &rule) || rule < 1u || rule > 17u) {
    out->invalid = 1;
    return -1;
  }
  if (!parse_dec_u32(fields[4], lens[4], &op_or_mode)) {
    out->invalid = 1;
    return -1;
  }
  if (!parse_dec_u32(fields[5], lens[5], &is_signed) || is_signed > 1u) {
    out->invalid = 1;
    return -1;
  }
  if (!tmt_rt_parse_hex_u64((const uint8_t *)fields[6], (uint32_t)lens[6], &param_u64)) {
    out->invalid = 1;
    return -1;
  }

  out->active = 1;
  out->build_id = build_id;
  out->site_id = site_id;
  out->rule = rule;
  out->op_or_mode = op_or_mode;
  out->is_signed = (uint8_t)is_signed;
  out->param_u64 = param_u64;
  return 1;
}

static int write_all_fd(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, p + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static void write_status_marker(const char *msg, size_t len) {
  int fd = g_rt.status_fd;
  if (fd < 0) return;
  /* Duplicate FD first so a concurrent thread closing/reusing the original FD number
     between fstat() and write() cannot redirect our marker to an unrelated file.
     Fall back to direct fstat+write only when EMFILE/ENFILE prevents duplication. */
  int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
  int target_fd = (dup_fd >= 0) ? dup_fd : fd;
  struct stat st;
  if (fstat(target_fd, &st) == 0 &&
      st.st_dev == g_rt.status_dev && st.st_ino == g_rt.status_ino) {
    (void)write_all_fd(target_fd, msg, len);
  }
  if (dup_fd >= 0) close(dup_fd);
}

static void open_status_fd_locked(void) {
  if (!g_rt.trace_dir[0] || g_rt.status_fd >= 0) return;
  char spath[1280];
  int pn = snprintf(spath, sizeof(spath), "%s/rt-status-%ld-%lx.log",
                    g_rt.trace_dir, (long)getpid(), (unsigned long)(uintptr_t)&g_rt);
  if (pn <= 0 || (size_t)pn >= sizeof(spath)) {
    g_rt.start_failed = 1;
    return;
  }
  int fd = open(spath, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0600);
  if (fd >= 0 && fd <= 2) {
    int nfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (nfd >= 0) {
      close(fd);
      fd = nfd;
    }
  }
  if (fd < 0) {
    g_rt.start_failed = 1;
    return;
  }
  struct stat st;
  if (fstat(fd, &st) != 0) {
    close(fd);
    g_rt.start_failed = 1;
    return;
  }
  /* Hold a shared flock across the root process and any un-exec'd fork children.
     O_CLOEXEC releases the child's reference on exec(), and process exit releases it on exit/_exit/SIGKILL.
     If an un-exec'd child is still alive when the parent exits, collect_trace_dir sees EWOULDBLOCK. */
  if (flock(fd, LOCK_SH | LOCK_NB) != 0) {
    close(fd);
    g_rt.start_failed = 1;
    return;
  }
  g_rt.status_fd = fd;
  g_rt.status_dev = st.st_dev;
  g_rt.status_ino = st.st_ino;
}

/* The program's short name, for the messages of tmtc ("femu_cli"): letters, digits and ._+- only */
static void program_name(char *out, size_t cap) {
  out[0] = '\0';
  char raw[64] = "";
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
  const char *n = getprogname();
  if (n) snprintf(raw, sizeof(raw), "%s", n);
#elif defined(__linux__)
  int fd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    ssize_t r = read(fd, raw, sizeof(raw) - 1);
    raw[r > 0 ? r : 0] = '\0';
    close(fd);
  }
#endif
  size_t k = 0;
  for (size_t i = 0; raw[i] && raw[i] != '\n' && k + 1 < cap && k < 32; i++) {
    char c = raw[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
              c == '_' || c == '+' || c == '-';
    out[k++] = ok ? c : '?';
  }
  out[k] = '\0';
}

/* PPID lets tmtc tell a process started by another traced one (whose missing .done is no worse
   than a fork child's) from one the test command started itself */
static int format_start_body(char *body, size_t cap) {
  char prog[40];
  program_name(prog, sizeof(prog));
  return snprintf(body, cap, "ABI %u\nBUILD %016llx\nSITES %u\nPID %ld\nFORKED %u\nPPID %ld\nPROG %s\n",
                  TMT_RT_ABI_VERSION,
                  (unsigned long long)g_rt.build_id,
                  g_rt.expected_sites,
                  (long)g_rt.owner_pid,
                  (unsigned)g_rt.is_fork_child,
                  (long)getppid(),
                  prog[0] ? prog : "?");
}

static void emit_start_file_locked(void) {
  if (!g_rt.trace_dir[0]) return;
  g_rt.owner_pid = getpid();
  uintptr_t addr = (uintptr_t)&g_rt;

  int fd = -1;
  char path[1280];
  for (uint32_t seq = 0; seq < 1024; seq++) {
    int n = snprintf(g_rt.instance_id, sizeof(g_rt.instance_id), "%ld-%lx-%u",
                     (long)g_rt.owner_pid, (unsigned long)addr, seq);
    if (n <= 0 || (size_t)n >= sizeof(g_rt.instance_id)) break;
    int pn = snprintf(path, sizeof(path), "%s/mod-%s.start", g_rt.trace_dir, g_rt.instance_id);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) break;
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd >= 0) {
      g_rt.load_seq = seq;
      break;
    }
    if (errno != EEXIST) break;
  }

  if (fd < 0) {
    g_rt.start_failed = 1;
    {
      const char smsg[] = "START_FAILED\n";
      write_status_marker(smsg, sizeof(smsg) - 1);
    }
    fprintf(stderr, "[TMT_RT_ERR] start_failed build=%016llx pid=%ld errno=%d\n",
            (unsigned long long)g_rt.build_id, (long)g_rt.owner_pid, errno);
    char fail_path[1280];
    int fn = snprintf(fail_path, sizeof(fail_path), "%s/err-%ld-%lx.fail",
                      g_rt.trace_dir, (long)g_rt.owner_pid, (unsigned long)addr);
    if (fn > 0 && (size_t)fn < sizeof(fail_path)) {
      int ffd = open(fail_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
      if (ffd >= 0) {
        const char msg[] = "START_FAILED\n";
        write_all_fd(ffd, msg, sizeof(msg) - 1);
        close(ffd);
      }
    }
    return;
  }

  char body[256];
  int blen = format_start_body(body, sizeof(body));
  int wrc = (blen > 0 && (size_t)blen < sizeof(body)) ? write_all_fd(fd, body, (size_t)blen) : -1;
  int crc = close(fd);
  if (wrc != 0 || crc != 0) {
    g_rt.start_failed = 1;
    {
      const char smsg[] = "START_WRITE_FAILED\n";
      write_status_marker(smsg, sizeof(smsg) - 1);
    }
    char msg_buf[256];
    int mlen = snprintf(msg_buf, sizeof(msg_buf),
                        "[TMT_RT_ERR] start_write_failed build=%016llx pid=%ld errno=%d\n",
                        (unsigned long long)g_rt.build_id, (long)g_rt.owner_pid, errno);
    if (mlen > 0) {
      size_t n = (size_t)mlen < sizeof(msg_buf) ? (size_t)mlen : sizeof(msg_buf) - 1;
      (void)write_all_fd(STDERR_FILENO, msg_buf, n);
    }
    char fail_path[1280];
    int fn = snprintf(fail_path, sizeof(fail_path), "%s/err-%ld-%lx.fail",
                      g_rt.trace_dir, (long)g_rt.owner_pid, (unsigned long)addr);
    if (fn > 0 && (size_t)fn < sizeof(fail_path)) {
      int ffd = open(fail_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
      if (ffd >= 0) {
        const char msg[] = "START_WRITE_FAILED\n";
        (void)write_all_fd(ffd, msg, sizeof(msg) - 1);
        close(ffd);
      }
    }
  }
}

/* Caller MUST hold g_rt.mu with thread cancellation disabled until after mutex unlock. */
static void ensure_fork_start_emitted_locked(void) {
  if (!g_rt.is_fork_child || g_rt.start_emitted || !g_rt.trace_dir[0]) return;
  emit_start_file_locked();
  g_rt.start_emitted = 1;
  atomic_store_explicit(&g_rt_fork_start_pending, 0u, memory_order_release);
}

static int emit_event_file_locked(const char *suffix, const char *payload, size_t plen) {
  if (!g_rt.trace_dir[0] || !g_rt.instance_id[0]) return -1;
  char path[1280];
  int pn = snprintf(path, sizeof(path), "%s/ev-%s.%s", g_rt.trace_dir, g_rt.instance_id, suffix);
  if (pn <= 0 || (size_t)pn >= sizeof(path)) return -1;
  int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
  if (fd < 0) return -1;
  int wrc = write_all_fd(fd, payload, plen);
  int crc = close(fd);
  if (wrc != 0 || crc != 0) return -1;
  return 0;
}

static void emit_event_error_locked(const char *suffix) {
  g_rt.start_failed = 1;
  {
    const char smsg[] = "EVENT_FAILED\n";
    write_status_marker(smsg, sizeof(smsg) - 1);
  }
  char msg_buf[256];
  int mlen = snprintf(msg_buf, sizeof(msg_buf),
                      "[TMT_RT_ERR] event_failed suffix=%s build=%016llx pid=%ld errno=%d\n",
                      suffix, (unsigned long long)g_rt.build_id, (long)g_rt.owner_pid, errno);
  if (mlen > 0) {
    size_t n = (size_t)mlen < sizeof(msg_buf) ? (size_t)mlen : sizeof(msg_buf) - 1;
    (void)write_all_fd(STDERR_FILENO, msg_buf, n);
  }
  if (g_rt.trace_dir[0]) {
    char fail_path[1280];
    int fn = snprintf(fail_path, sizeof(fail_path), "%s/err-%ld-%lx-ev.fail",
                      g_rt.trace_dir, (long)g_rt.owner_pid, (unsigned long)(uintptr_t)&g_rt);
    if (fn > 0 && (size_t)fn < sizeof(fail_path)) {
      int ffd = open(fail_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
      if (ffd >= 0) {
        const char msg[] = "EVENT_FAILED\n";
        (void)write_all_fd(ffd, msg, sizeof(msg) - 1);
        close(ffd);
      }
    }
  }
}

static void tmt_rt_flush(void) {
  if (!g_rt.trace_dir[0]) return;
  tmt_rt_in_probe = 1;
  pthread_mutex_lock(&g_rt.mu);
  if (g_rt.flushed) {
    pthread_mutex_unlock(&g_rt.mu);
    tmt_rt_in_probe = 0;
    return;
  }
  g_rt.flushed = 1;
  atomic_store_explicit(&g_rt_flushed_atomic, 1u, memory_order_release);

  uint64_t build_id = g_rt.build_id;
  uint64_t overflow_sites = g_rt.overflow_sites;
  uint64_t reentrant_skipped = atomic_load_explicit(&g_rt.reentrant_skipped, memory_order_relaxed);
  uint8_t start_failed = g_rt.start_failed;
  uint8_t invalid_spec = g_rt.mutant.invalid;
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  uint32_t active_site = atomic_load_explicit(&g_rt_active_site, memory_order_relaxed);
  uint32_t limit = g_rt.max_touched_site;
  if (limit > TMT_RT_MAX_SITES) limit = TMT_RT_MAX_SITES;
  char inst[128];
  memcpy(inst, g_rt.instance_id, sizeof(inst));

  tmt_rt_slot single_snap;
  memset(&single_snap, 0, sizeof(single_snap));
  tmt_rt_slot *snap = NULL;
  bool use_single = (mode == TMT_MODE_REPLAY);

  if (use_single) {
    if (active_site < TMT_RT_MAX_SITES) {
      single_snap = g_rt.slots[active_site];
    }
  } else if (limit > 0) {
    snap = (tmt_rt_slot *)malloc(sizeof(tmt_rt_slot) * (size_t)limit);
    if (snap) {
      memcpy(snap, g_rt.slots, sizeof(tmt_rt_slot) * (size_t)limit);
    }
  }
  pthread_mutex_unlock(&g_rt.mu);
  tmt_rt_in_probe = 0;

  if (!inst[0] || (!use_single && limit > 0 && !snap)) {
    free(snap);
    return;
  }

  char tmp_path[1280];
  char done_path[1280];
  int tn = snprintf(tmp_path, sizeof(tmp_path), "%s/mod-%s.done.tmp", g_rt.trace_dir, inst);
  int dn = snprintf(done_path, sizeof(done_path), "%s/mod-%s.done", g_rt.trace_dir, inst);
  if (tn <= 0 || (size_t)tn >= sizeof(tmp_path) || dn <= 0 || (size_t)dn >= sizeof(done_path)) {
    free(snap);
    return;
  }

  FILE *fp = fopen(tmp_path, "w");
  if (!fp) {
    free(snap);
    return;
  }

  uint64_t hash = 14695981039346656037ULL;
  uint64_t emitted = 0;
  char line[256];
  int hlen = snprintf(line, sizeof(line), "HDR\t%u\t%016llx\t%u\n",
                      TMT_RT_ABI_VERSION, (unsigned long long)build_id,
                      (unsigned)invalid_spec);
  if (hlen > 0) {
    fwrite(line, 1, (size_t)hlen, fp);
    hash = fnv1a_update(hash, line, (size_t)hlen);
  }

  if (use_single) {
    if (active_site < TMT_RT_MAX_SITES && (single_snap.reached || single_snap.count > 0)) {
      const tmt_rt_slot *s = &single_snap;
      int len = snprintf(line, sizeof(line),
        "S\t%u\t%u\t%u\t%llu\t%u\t%u\t%016llx\t%u\t%u\t%016llx\t%u\t%016llx\t%u\t%u\t%u\n",
        active_site,
        s->dom, s->op, (unsigned long long)s->count, s->order_mask,
        (unsigned)s->has_below, (unsigned long long)s->max_below,
        (unsigned)s->has_eq, (unsigned)s->has_above, (unsigned long long)s->min_above,
        (unsigned)s->rhs_const, (unsigned long long)s->last_rhs,
        (unsigned)s->overflow_hit, (unsigned)s->reached, (unsigned)s->diverged);
      if (len > 0) {
        fwrite(line, 1, (size_t)len, fp);
        hash = fnv1a_update(hash, line, (size_t)len);
        emitted++;
      }
    }
  } else {
    for (uint32_t i = 0; i < limit; i++) {
      const tmt_rt_slot *s = &snap[i];
      if (!s->reached && s->count == 0) continue;
      int len = snprintf(line, sizeof(line),
        "S\t%u\t%u\t%u\t%llu\t%u\t%u\t%016llx\t%u\t%u\t%016llx\t%u\t%016llx\t%u\t%u\t%u\n",
        i,
        s->dom, s->op, (unsigned long long)s->count, s->order_mask,
        (unsigned)s->has_below, (unsigned long long)s->max_below,
        (unsigned)s->has_eq, (unsigned)s->has_above, (unsigned long long)s->min_above,
        (unsigned)s->rhs_const, (unsigned long long)s->last_rhs,
        (unsigned)s->overflow_hit, (unsigned)s->reached, (unsigned)s->diverged);
      if (len > 0) {
        fwrite(line, 1, (size_t)len, fp);
        hash = fnv1a_update(hash, line, (size_t)len);
        emitted++;
      }
    }
  }

  fprintf(fp, "END\t%llu\t%016llx\t%llu\t%llu\t%u\n",
          (unsigned long long)emitted,
          (unsigned long long)hash,
          (unsigned long long)overflow_sites,
          (unsigned long long)reentrant_skipped,
          (unsigned)start_failed);
  fclose(fp);
  rename(tmp_path, done_path);
  free(snap);
}

static void tmt_rt_atfork_prepare(void) {
  pthread_mutex_lock(&g_rt.mu);
}

static void tmt_rt_atfork_parent(void) {
  pthread_mutex_unlock(&g_rt.mu);
}

static void tmt_rt_atfork_child(void) {
  pthread_mutex_unlock(&g_rt.mu);
  pthread_mutex_destroy(&g_rt.mu);
  pthread_mutex_init(&g_rt.mu, NULL);
  uint32_t clear_n = g_rt.max_touched_site;
  if (clear_n > TMT_RT_MAX_SITES) clear_n = TMT_RT_MAX_SITES;
  if (clear_n > 0) {
    memset(g_rt.slots, 0, sizeof(tmt_rt_slot) * (size_t)clear_n);
    tmt_fast_obs *arr = atomic_load_explicit(&g_fast_obs, memory_order_relaxed);
    if (arr) memset(arr, 0, sizeof(tmt_fast_obs) * (size_t)clear_n);
  }
  g_rt.max_touched_site = 0;
  g_rt.overflow_sites = 0;
  atomic_store_explicit(&g_rt.reentrant_skipped, 0ULL, memory_order_relaxed);
  atomic_store_explicit(&g_rt.target_flags_fast, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_rt.post_flush_obs, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_rt_flushed_atomic, 0u, memory_order_relaxed);
  g_rt.start_failed = 0;
  g_rt.flushed = 0;
  g_rt.reached_emitted = 0;
  g_rt.diverged_emitted = 0;
  g_rt.overflow_emitted = 0;
  g_rt.is_fork_child = 1;
  g_rt.start_emitted = 0;
  g_rt.owner_pid = getpid();
  g_rt.instance_id[0] = '\0';
  /* Lazy .start emission: defer creating mod-*.start (FORKED 1) until this child
     actually reaches an instrumented probe, so fork()+exec()/_exit() helpers that
     never touch instrumented code do not disable baseline shortcuts. */
  atomic_store_explicit(&g_rt_fork_start_pending, g_rt.trace_dir[0] ? 1u : 0u, memory_order_relaxed);
}

static void tmt_rt_init_once(void) {
  const char *tdir = getenv("TMT_C_TRACE_DIR");
  if (tdir && tdir[0]) {
    size_t n = strlen(tdir);
    if (n < sizeof(g_rt.trace_dir)) {
      memcpy(g_rt.trace_dir, tdir, n + 1);
    }
  }
  const char *mspec = getenv("TMT_C_MUTANT");
  if (mspec && mspec[0]) {
    if (tmt_rt_parse_mutant_spec(mspec, &g_rt.mutant) < 0) {
      fprintf(stderr, "[TMT_RT_ERR] invalid_mutant_spec=%s\n", mspec);
    }
  }
  if (g_rt.mutant.invalid) {
    atomic_store_explicit(&g_rt_mode, TMT_MODE_INVALID, memory_order_relaxed);
    atomic_store_explicit(&g_rt_active_site, TMT_RT_MAX_SITES, memory_order_relaxed);
    __atomic_store_n(&tmt_rt_fast_active_site, TMT_RT_FAST_SLOWPATH, __ATOMIC_RELEASE);
  } else if (g_rt.mutant.active) {
    atomic_store_explicit(&g_rt_mode, TMT_MODE_REPLAY, memory_order_relaxed);
    atomic_store_explicit(&g_rt_active_site, g_rt.mutant.site_id, memory_order_relaxed);
    __atomic_store_n(&tmt_rt_fast_active_site,
                     (g_rt.mutant.site_id < TMT_RT_MAX_SITES) ? g_rt.mutant.site_id : TMT_RT_FAST_SLOWPATH,
                     __ATOMIC_RELEASE);
  } else if (g_rt.trace_dir[0]) {
    atomic_store_explicit(&g_rt_mode, TMT_MODE_BASELINE, memory_order_relaxed);
    atomic_store_explicit(&g_rt_active_site, TMT_RT_MAX_SITES, memory_order_relaxed);
    __atomic_store_n(&tmt_rt_fast_active_site, TMT_RT_FAST_SLOWPATH, __ATOMIC_RELEASE);
    tmt_fast_obs *arr = (tmt_fast_obs *)calloc(TMT_RT_MAX_SITES, sizeof(tmt_fast_obs));
    if (arr) atomic_store_explicit(&g_fast_obs, arr, memory_order_release);
  } else {
    atomic_store_explicit(&g_rt_mode, TMT_MODE_CONTROL, memory_order_relaxed);
    atomic_store_explicit(&g_rt_active_site, TMT_RT_MAX_SITES, memory_order_relaxed);
    __atomic_store_n(&tmt_rt_fast_active_site, TMT_RT_FAST_OFF, __ATOMIC_RELEASE);
  }
  pthread_atfork(tmt_rt_atfork_prepare, tmt_rt_atfork_parent, tmt_rt_atfork_child);
  atexit(tmt_rt_flush);
  if (g_rt.trace_dir[0]) {
    pthread_mutex_lock(&g_rt.mu);
    open_status_fd_locked();
    emit_start_file_locked();
    g_rt.start_emitted = 1;
    atomic_store_explicit(&g_rt_fork_start_pending, 0u, memory_order_relaxed);
    pthread_mutex_unlock(&g_rt.mu);
  }
  atomic_store_explicit(&g_rt_inited, 1, memory_order_release);
}

__attribute__((constructor))
static void tmt_rt_ctor(void) {
  pthread_once(&g_rt_once, tmt_rt_init_once);
}

__attribute__((destructor))
static void tmt_rt_dtor(void) {
  tmt_rt_flush();
}

void tmt_rt_register_build(uint64_t build_id, uint32_t site_count) {
  pthread_once(&g_rt_once, tmt_rt_init_once);
  pthread_mutex_lock(&g_rt.mu);
  if (g_rt.build_id == 0) {
    g_rt.build_id = build_id;
    g_rt.expected_sites = site_count;
    if (g_rt.trace_dir[0] && g_rt.instance_id[0]) {
      /* Rewrite start file with registered build_id so parent sees exact build_id. */
      char path[1280];
      int pn = snprintf(path, sizeof(path), "%s/mod-%s.start", g_rt.trace_dir, g_rt.instance_id);
      if (pn > 0 && (size_t)pn < sizeof(path)) {
        int fd = open(path, O_WRONLY | O_TRUNC, 0600);
        if (fd >= 0) {
          char body[256];
          int blen = format_start_body(body, sizeof(body));
          if (blen > 0) write_all_fd(fd, body, (size_t)blen);
          close(fd);
        }
      }
    }
  }
  pthread_mutex_unlock(&g_rt.mu);
}

static int mutant_matches(uint32_t site_id) {
  uint64_t registered = atomic_load_explicit(&g_rt.build_id, memory_order_relaxed);
  return g_rt.mutant.active && !g_rt.mutant.invalid &&
         g_rt.mutant.site_id == site_id &&
         (g_rt.mutant.build_id == 0 || registered == 0 || g_rt.mutant.build_id == registered);
}

static void note_site_overflow(void) {
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return;
  }
  tmt_rt_in_probe = 1;
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  pthread_mutex_lock(&g_rt.mu);
  if (!g_rt.flushed) ensure_fork_start_emitted_locked();
  g_rt.overflow_sites++;
  pthread_mutex_unlock(&g_rt.mu);
  (void)pthread_setcancelstate(old_cancel, NULL);
  tmt_rt_in_probe = 0;
}

static void emit_post_flush_error(void) {
  if (atomic_exchange_explicit(&g_rt.post_flush_obs, 1u, memory_order_acq_rel) != 0u) return;
  {
    const char smsg[] = "POST_FLUSH_OBS\n";
    write_status_marker(smsg, sizeof(smsg) - 1);
  }
  fprintf(stderr, "[TMT_RT_ERR] post_flush_obs build=%016llx pid=%ld\n",
          (unsigned long long)g_rt.build_id, (long)g_rt.owner_pid);
  if (g_rt.trace_dir[0]) {
    char fail_path[1280];
    int fn = snprintf(fail_path, sizeof(fail_path), "%s/err-%ld-%lx-postflush.fail",
                      g_rt.trace_dir, (long)g_rt.owner_pid, (unsigned long)(uintptr_t)&g_rt);
    if (fn > 0 && (size_t)fn < sizeof(fail_path)) {
      int ffd = open(fail_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
      if (ffd >= 0) {
        const char msg[] = "POST_FLUSH_OBS\n";
        write_all_fd(ffd, msg, sizeof(msg) - 1);
        close(ffd);
      }
    }
  }
}

static inline void record_replay_target(uint32_t site_id, uint32_t dom, uint32_t op,
                                        int did_diverge, uint8_t overflow_hit) {
  uint8_t need = 1u | (did_diverge ? 2u : 0u) | (overflow_hit ? 4u : 0u);
  uint8_t have = atomic_load_explicit(&g_rt.target_flags_fast, memory_order_acquire);
  if (__builtin_expect(!atomic_load_explicit(&g_rt_flushed_atomic, memory_order_acquire) &&
                       (have & need) == need, 1)) {
    return;
  }
  bool post_flush = false;
  uint8_t published = 0u;
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  pthread_mutex_lock(&g_rt.mu);
  if (g_rt.flushed) {
    post_flush = true;
  } else {
    ensure_fork_start_emitted_locked();
    if (site_id < TMT_RT_MAX_SITES) {
      tmt_rt_slot *s = &g_rt.slots[site_id];
      s->reached = 1;
      if (s->count == 0) s->count = 1;
      s->dom = dom;
      s->op = op;
      if (overflow_hit) s->overflow_hit = 1;
      if (did_diverge) s->diverged = 1;
      if (site_id + 1u > g_rt.max_touched_site) g_rt.max_touched_site = site_id + 1u;
    } else {
      g_rt.overflow_sites++;
    }
  }
  /* Persist event files synchronously under mutex (with thread cancellation disabled)
     BEFORE publishing fast flags, so no concurrent thread can return from probe and
     _exit/exec before disk write finishes, and cancellation cannot leak g_rt.mu. */
  if (!post_flush && g_rt.trace_dir[0]) {
    if (!g_rt.reached_emitted) {
      if (emit_event_file_locked("reached", "R\n", 2) == 0) {
        g_rt.reached_emitted = 1;
      } else {
        emit_event_error_locked("reached");
      }
    }
    if (did_diverge && !g_rt.diverged_emitted) {
      if (emit_event_file_locked("diverged", "D\n", 2) == 0) {
        g_rt.diverged_emitted = 1;
      } else {
        emit_event_error_locked("diverged");
      }
    }
    if (overflow_hit && !g_rt.overflow_emitted) {
      if (emit_event_file_locked("overflow", "O\n", 2) == 0) {
        g_rt.overflow_emitted = 1;
      } else {
        emit_event_error_locked("overflow");
      }
    }
    if (g_rt.reached_emitted) published |= 1u;
    if (g_rt.diverged_emitted) published |= 2u;
    if (g_rt.overflow_emitted) published |= 4u;
  } else if (!post_flush) {
    published = need;
  }
  pthread_mutex_unlock(&g_rt.mu);
  if (post_flush) emit_post_flush_error();
  (void)pthread_setcancelstate(old_cancel, NULL);
  if (published) atomic_fetch_or_explicit(&g_rt.target_flags_fast, published, memory_order_release);
}

static inline void record_baseline_u64(uint32_t site_id, uint32_t dom, uint32_t op,
                                       uint64_t lrank, uint64_t rrank) {
  if (__builtin_expect(fast_obs_u64_subsumed(site_id, lrank, rrank), 1)) {
    return;
  }
  bool post_flush = false;
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  pthread_mutex_lock(&g_rt.mu);
  if (g_rt.flushed) {
    post_flush = true;
  } else {
    ensure_fork_start_emitted_locked();
    if (site_id < TMT_RT_MAX_SITES) {
      tmt_rt_slot *s = &g_rt.slots[site_id];
      tmt_rt_slot_record_u64(s, dom, op, lrank, rrank);
      fast_obs_u64_publish_locked(site_id, s);
      if (site_id + 1u > g_rt.max_touched_site) g_rt.max_touched_site = site_id + 1u;
    } else {
      g_rt.overflow_sites++;
    }
  }
  pthread_mutex_unlock(&g_rt.mu);
  if (post_flush) emit_post_flush_error();
  (void)pthread_setcancelstate(old_cancel, NULL);
}

int tmt_rt_cmp_i32(uint32_t site_id, int32_t lhs, int32_t rhs, uint32_t op) {
  tmt_rt_ensure_init();
  int orig = tmt_rt_eval_cmp_i32_op(op, lhs, rhs);
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  if (mode == TMT_MODE_CONTROL) return orig;
  if (__builtin_expect(mode == TMT_MODE_REPLAY && site_id != atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), 1)) {
    if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) note_site_overflow();
    return orig;
  }
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return orig;
  }
  tmt_rt_in_probe = 1;

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    uint8_t overflow_hit = 0;
    if (mutant_matches(site_id)) {
      uint32_t rule = g_rt.mutant.rule;
      if (rule == TMT_RULE_CMP_BOUNDARY || rule == TMT_RULE_CMP_NEGATION) {
        res = tmt_rt_eval_cmp_i32_op(g_rt.mutant.op_or_mode, lhs, rhs);
      } else if (rule == TMT_RULE_INT_THRESHOLD) {
        int32_t k = (int32_t)(int64_t)g_rt.mutant.param_u64;
        res = tmt_rt_eval_cmp_i32_op(op, lhs, k);
      } else if (rule == TMT_RULE_CMP_MARGIN) {
        if (g_rt.mutant.op_or_mode == 1u) {
          if (rhs == INT32_MIN) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_i32_op(op, lhs, (int32_t)(rhs - 1)); }
        } else if (g_rt.mutant.op_or_mode == 2u) {
          if (rhs == INT32_MAX) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_i32_op(op, lhs, (int32_t)(rhs + 1)); }
        }
      }
      record_replay_target(site_id, TMT_DOM_I32, op, res != orig, overflow_hit);
    }
    tmt_rt_in_probe = 0;
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_I32, op, tmt_rt_rank_i64((int64_t)lhs), tmt_rt_rank_i64((int64_t)rhs));
  tmt_rt_in_probe = 0;
  return orig;
}

int tmt_rt_cmp_u32(uint32_t site_id, uint32_t lhs, uint32_t rhs, uint32_t op) {
  tmt_rt_ensure_init();
  int orig = tmt_rt_eval_cmp_u32_op(op, lhs, rhs);
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  if (mode == TMT_MODE_CONTROL) return orig;
  if (__builtin_expect(mode == TMT_MODE_REPLAY && site_id != atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), 1)) {
    if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) note_site_overflow();
    return orig;
  }
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return orig;
  }
  tmt_rt_in_probe = 1;

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    uint8_t overflow_hit = 0;
    if (mutant_matches(site_id)) {
      uint32_t rule = g_rt.mutant.rule;
      if (rule == TMT_RULE_CMP_BOUNDARY || rule == TMT_RULE_CMP_NEGATION) {
        res = tmt_rt_eval_cmp_u32_op(g_rt.mutant.op_or_mode, lhs, rhs);
      } else if (rule == TMT_RULE_INT_THRESHOLD) {
        uint32_t k = (uint32_t)g_rt.mutant.param_u64;
        res = tmt_rt_eval_cmp_u32_op(op, lhs, k);
      } else if (rule == TMT_RULE_CMP_MARGIN) {
        if (g_rt.mutant.op_or_mode == 1u) {
          if (rhs == 0u) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_u32_op(op, lhs, rhs - 1u); }
        } else if (g_rt.mutant.op_or_mode == 2u) {
          if (rhs == UINT32_MAX) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_u32_op(op, lhs, rhs + 1u); }
        }
      }
      record_replay_target(site_id, TMT_DOM_U32, op, res != orig, overflow_hit);
    }
    tmt_rt_in_probe = 0;
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_U32, op, (uint64_t)lhs, (uint64_t)rhs);
  tmt_rt_in_probe = 0;
  return orig;
}

int tmt_rt_cmp_i64(uint32_t site_id, int64_t lhs, int64_t rhs, uint32_t op) {
  tmt_rt_ensure_init();
  int orig = tmt_rt_eval_cmp_i64_op(op, lhs, rhs);
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  if (mode == TMT_MODE_CONTROL) return orig;
  if (__builtin_expect(mode == TMT_MODE_REPLAY && site_id != atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), 1)) {
    if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) note_site_overflow();
    return orig;
  }
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return orig;
  }
  tmt_rt_in_probe = 1;

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    uint8_t overflow_hit = 0;
    if (mutant_matches(site_id)) {
      uint32_t rule = g_rt.mutant.rule;
      if (rule == TMT_RULE_CMP_BOUNDARY || rule == TMT_RULE_CMP_NEGATION) {
        res = tmt_rt_eval_cmp_i64_op(g_rt.mutant.op_or_mode, lhs, rhs);
      } else if (rule == TMT_RULE_INT_THRESHOLD) {
        int64_t k = (int64_t)g_rt.mutant.param_u64;
        res = tmt_rt_eval_cmp_i64_op(op, lhs, k);
      } else if (rule == TMT_RULE_CMP_MARGIN) {
        if (g_rt.mutant.op_or_mode == 1u) {
          if (rhs == INT64_MIN) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_i64_op(op, lhs, rhs - 1LL); }
        } else if (g_rt.mutant.op_or_mode == 2u) {
          if (rhs == INT64_MAX) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_i64_op(op, lhs, rhs + 1LL); }
        }
      }
      record_replay_target(site_id, TMT_DOM_I64, op, res != orig, overflow_hit);
    }
    tmt_rt_in_probe = 0;
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_I64, op, tmt_rt_rank_i64(lhs), tmt_rt_rank_i64(rhs));
  tmt_rt_in_probe = 0;
  return orig;
}

int tmt_rt_cmp_u64(uint32_t site_id, uint64_t lhs, uint64_t rhs, uint32_t op) {
  tmt_rt_ensure_init();
  int orig = tmt_rt_eval_cmp_u64_op(op, lhs, rhs);
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  if (mode == TMT_MODE_CONTROL) return orig;
  if (__builtin_expect(mode == TMT_MODE_REPLAY && site_id != atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), 1)) {
    if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) note_site_overflow();
    return orig;
  }
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return orig;
  }
  tmt_rt_in_probe = 1;

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    uint8_t overflow_hit = 0;
    if (mutant_matches(site_id)) {
      uint32_t rule = g_rt.mutant.rule;
      if (rule == TMT_RULE_CMP_BOUNDARY || rule == TMT_RULE_CMP_NEGATION) {
        res = tmt_rt_eval_cmp_u64_op(g_rt.mutant.op_or_mode, lhs, rhs);
      } else if (rule == TMT_RULE_INT_THRESHOLD) {
        res = tmt_rt_eval_cmp_u64_op(op, lhs, g_rt.mutant.param_u64);
      } else if (rule == TMT_RULE_CMP_MARGIN) {
        if (g_rt.mutant.op_or_mode == 1u) {
          if (rhs == 0ULL) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_u64_op(op, lhs, rhs - 1ULL); }
        } else if (g_rt.mutant.op_or_mode == 2u) {
          if (rhs == UINT64_MAX) { overflow_hit = 1; }
          else { res = tmt_rt_eval_cmp_u64_op(op, lhs, rhs + 1ULL); }
        }
      }
      record_replay_target(site_id, TMT_DOM_U64, op, res != orig, overflow_hit);
    }
    tmt_rt_in_probe = 0;
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_U64, op, lhs, rhs);
  tmt_rt_in_probe = 0;
  return orig;
}

static int eval_f64_op(uint32_t op, double lhs, double rhs) {
  switch (op) {
    case TMT_OP_LT: return lhs < rhs ? 1 : 0;
    case TMT_OP_LE: return lhs <= rhs ? 1 : 0;
    case TMT_OP_GT: return lhs > rhs ? 1 : 0;
    case TMT_OP_GE: return lhs >= rhs ? 1 : 0;
    case TMT_OP_EQ: return lhs == rhs ? 1 : 0;
    case TMT_OP_NE: return lhs != rhs ? 1 : 0;
    default: return 0;
  }
}

int tmt_rt_cmp_f64(uint32_t site_id, double lhs, double rhs, uint32_t op) {
  tmt_rt_ensure_init();
  int orig = eval_f64_op(op, lhs, rhs);
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  if (mode == TMT_MODE_CONTROL) return orig;
  if (__builtin_expect(mode == TMT_MODE_REPLAY && site_id != atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), 1)) {
    if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) note_site_overflow();
    return orig;
  }
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return orig;
  }
  tmt_rt_in_probe = 1;

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    if (mutant_matches(site_id)) {
      if (g_rt.mutant.rule == TMT_RULE_CMP_BOUNDARY || g_rt.mutant.rule == TMT_RULE_CMP_NEGATION) {
        res = eval_f64_op(g_rt.mutant.op_or_mode, lhs, rhs);
      }
      record_replay_target(site_id, TMT_DOM_F64, op, res != orig, 0);
    }
    tmt_rt_in_probe = 0;
    return res;
  }

  uint32_t mask = 0;
  if (isnan(lhs) || isnan(rhs)) mask = TMT_MASK_UNORDERED;
  else if (lhs < rhs) mask = TMT_MASK_BELOW;
  else if (lhs == rhs) mask = TMT_MASK_EQ;
  else mask = TMT_MASK_ABOVE;

  bool post_flush = false;
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  pthread_mutex_lock(&g_rt.mu);
  if (g_rt.flushed) {
    post_flush = true;
  } else {
    ensure_fork_start_emitted_locked();
    if (site_id < TMT_RT_MAX_SITES) {
      tmt_rt_slot *s = &g_rt.slots[site_id];
      s->reached = 1;
      if (s->count < UINT64_MAX) s->count++;
      s->dom = TMT_DOM_F64;
      s->op = op;
      s->order_mask |= mask;
      if (mask == TMT_MASK_EQ) s->has_eq = 1;
      if (site_id + 1u > g_rt.max_touched_site) g_rt.max_touched_site = site_id + 1u;
    } else {
      g_rt.overflow_sites++;
    }
  }
  pthread_mutex_unlock(&g_rt.mu);
  if (post_flush) emit_post_flush_error();
  (void)pthread_setcancelstate(old_cancel, NULL);
  tmt_rt_in_probe = 0;
  return orig;
}

int tmt_rt_cmp_ptr(uint32_t site_id, const void *lhs, const void *rhs, uint32_t op) {
  tmt_rt_ensure_init();
  int orig = (op == TMT_OP_EQ) ? (lhs == rhs ? 1 : 0) : (op == TMT_OP_NE ? (lhs != rhs ? 1 : 0) : 0);
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  if (mode == TMT_MODE_CONTROL) return orig;
  if (__builtin_expect(mode == TMT_MODE_REPLAY && site_id != atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), 1)) {
    if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) note_site_overflow();
    return orig;
  }
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return orig;
  }
  tmt_rt_in_probe = 1;

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    if (mutant_matches(site_id)) {
      if (g_rt.mutant.rule == TMT_RULE_CMP_NEGATION) {
        uint32_t mop = g_rt.mutant.op_or_mode;
        res = (mop == TMT_OP_EQ) ? (lhs == rhs ? 1 : 0) : (mop == TMT_OP_NE ? (lhs != rhs ? 1 : 0) : orig);
      }
      record_replay_target(site_id, TMT_DOM_PTR, op, res != orig, 0);
    }
    tmt_rt_in_probe = 0;
    return res;
  }

  bool post_flush = false;
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  pthread_mutex_lock(&g_rt.mu);
  if (g_rt.flushed) {
    post_flush = true;
  } else {
    ensure_fork_start_emitted_locked();
    if (site_id < TMT_RT_MAX_SITES) {
      tmt_rt_slot *s = &g_rt.slots[site_id];
      s->reached = 1;
      if (s->count < UINT64_MAX) s->count++;
      s->dom = TMT_DOM_PTR;
      s->op = op;
      s->order_mask |= (lhs == rhs) ? TMT_MASK_EQ : TMT_MASK_ABOVE;
      if (lhs == rhs) s->has_eq = 1;
      if (site_id + 1u > g_rt.max_touched_site) g_rt.max_touched_site = site_id + 1u;
    } else {
      g_rt.overflow_sites++;
    }
  }
  pthread_mutex_unlock(&g_rt.mu);
  if (post_flush) emit_post_flush_error();
  (void)pthread_setcancelstate(old_cancel, NULL);
  tmt_rt_in_probe = 0;
  return orig;
}

uint32_t tmt_rt_logic_mode(uint32_t site_id) {
  tmt_rt_ensure_init();
  uint8_t mode = atomic_load_explicit(&g_rt_mode, memory_order_relaxed);
  if (mode == TMT_MODE_CONTROL) return 0u;
  if (__builtin_expect(mode == TMT_MODE_REPLAY && site_id != atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), 1)) {
    if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) note_site_overflow();
    return 0u;
  }
  if (tmt_rt_in_probe) {
    atomic_fetch_add_explicit(&g_rt.reentrant_skipped, 1ULL, memory_order_relaxed);
    return 0u;
  }
  tmt_rt_in_probe = 1;

  if (mode == TMT_MODE_REPLAY) {
    if (mutant_matches(site_id)) {
      record_replay_target(site_id, 0u, 0u, 0, 0);
      tmt_rt_in_probe = 0;
      return g_rt.mutant.op_or_mode;
    }
    tmt_rt_in_probe = 0;
    return 0u;
  }

  bool post_flush = false;
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  pthread_mutex_lock(&g_rt.mu);
  if (g_rt.flushed) {
    post_flush = true;
  } else {
    ensure_fork_start_emitted_locked();
    if (site_id < TMT_RT_MAX_SITES) {
      tmt_rt_slot *s = &g_rt.slots[site_id];
      s->reached = 1;
      if (s->count < UINT64_MAX) s->count++;
      if (site_id + 1u > g_rt.max_touched_site) g_rt.max_touched_site = site_id + 1u;
    } else {
      g_rt.overflow_sites++;
    }
  }
  pthread_mutex_unlock(&g_rt.mu);
  if (post_flush) emit_post_flush_error();
  (void)pthread_setcancelstate(old_cancel, NULL);
  tmt_rt_in_probe = 0;
  return 0u;
}

void tmt_rt_mark_reached(uint32_t site_id) {
  (void)tmt_rt_logic_mode(site_id);
}
