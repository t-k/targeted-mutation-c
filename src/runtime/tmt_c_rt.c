#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#elif !defined(_DEFAULT_SOURCE)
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
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach_init.h>
#include <mach/thread_switch.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#endif

#define TMT_MODE_CONTROL  0u
#define TMT_MODE_BASELINE 1u
#define TMT_MODE_REPLAY   2u
#define TMT_MODE_INVALID  3u

/* What the selected site did in this process (target_seen, target_published) */
#define TMT_EV_REACHED  1u
#define TMT_EV_DIVERGED 2u
#define TMT_EV_OVERFLOW 4u

#define TMT_NO_INSTANCE UINT32_MAX

/*
 * A probe runs in the middle of the user's program: in any thread, in a signal handler that
 * interrupted another probe, and next to test doubles of close(), write() or malloc(). So a probe
 *  - enters the kernel through the rt_* calls below, never through a libc name the program may
 *    define or wrap (-Wl,--wrap=close), and allocates nothing;
 *  - in replay mode takes no lock: the selected site is a few atomics and event files whose bytes
 *    are the same whoever writes them;
 *  - in baseline mode never waits for a lock its own thread holds: such an observation (made by a
 *    signal handler) is put in g_deferred and recorded by the probe the handler interrupted.
 */
typedef struct tmt_rt_state_s {
  /* The thread that is changing slots[] (0: none). A lock of our own, because its holder has to be
     known: a signal handler must not wait for the thread it interrupted */
  _Atomic uintptr_t lock_owner;
  /* Written once under the lock by tmt_rt_register_build; read lock-free by replay probes of other
     threads (a module can register while they run), so it must be atomic */
  _Atomic uint64_t build_id;
  _Atomic uint32_t expected_sites;
  _Atomic uint32_t instance_seq; /* of mod-<pid>-<addr>-<seq> (TMT_NO_INSTANCE: no .start yet) */
  uint32_t max_touched_site; /* 1 + max site_id written in slots[] */
  pid_t owner_pid;
  pid_t parent_pid;
  _Atomic uint64_t overflow_sites;
  /* Replay mode: what the selected site did (TMT_EV_*), and which of it has its event file */
  _Atomic uint8_t target_seen;
  _Atomic uint8_t target_published;
  _Atomic uint32_t target_dom;
  _Atomic uint32_t target_op;
  _Atomic uint8_t post_flush_obs;
  _Atomic uint8_t start_failed;
  uint8_t flushed;
  uint8_t is_fork_child;
  uint32_t nested_forks; /* fork() calls in progress made while this thread held the lock already */
  int status_fd;
  dev_t status_dev;
  ino_t status_ino;
  char trace_dir[1024];
  char program[40];
  tmt_rt_mutant_spec mutant;
  tmt_rt_slot slots[TMT_RT_MAX_SITES];
} tmt_rt_state;

static tmt_rt_state g_rt = {
  .instance_seq = TMT_NO_INSTANCE,
  .status_fd = -1
};

/* One comparison seen in baseline mode. dom I32..U64: lhs and rhs are ranks; else only mask counts
   (dom 0: a logic site, which has no operands). */
typedef struct tmt_rt_obs_s {
  uint32_t site_id;
  uint32_t dom;
  uint32_t op;
  uint32_t mask;
  uint64_t lhs;
  uint64_t rhs;
} tmt_rt_obs;

/* Observations of signal handlers that interrupted a probe holding the lock */
#define TMT_DEFERRED_MAX 64u
#define TMT_DEFERRED_FREE    0u
#define TMT_DEFERRED_WRITING 1u
#define TMT_DEFERRED_READY   2u
typedef struct tmt_rt_deferred_s {
  _Atomic uint32_t state;
  tmt_rt_obs obs;
} tmt_rt_deferred;
static tmt_rt_deferred g_deferred[TMT_DEFERRED_MAX];
static _Atomic uint8_t g_deferred_any = 0;

static pthread_once_t g_rt_once = PTHREAD_ONCE_INIT;
static _Atomic int g_rt_inited = 0;
static _Atomic uint8_t g_rt_mode = TMT_MODE_CONTROL;
static _Atomic uint32_t g_rt_active_site = TMT_RT_MAX_SITES;
static _Atomic uint8_t g_rt_flushed_atomic = 0;
static _Atomic uint8_t g_rt_fork_start_pending = 0;

/* Exported to instrumented TUs for Phase 2 inline fast gate (immutable after ctor) */
uint32_t tmt_rt_fast_active_site = TMT_RT_FAST_SLOWPATH;

/*
 * Lock-free atomic summary for baseline subsumption fast-path (TLA+ RuntimePublish.tla).
 * Allocated lazily ONLY in baseline mode (zero overhead in replay/control mode).
 * Flags bits: 1=rhs_init, 2=rhs_const_broken, 4=has_below, 8=has_eq, 16=has_above, 32=has_unordered,
 * 64=reached (a site without operands: a flag with no payload, as has_eq is in the model).
 * Invariant: max_below / min_above / last_rhs are stored BEFORE publishing flags with release order.
 */
#define TMT_FO_RHS_INIT   1u
#define TMT_FO_RHS_BROKEN 2u
#define TMT_FO_HAS_BELOW  4u
#define TMT_FO_HAS_EQ     8u
#define TMT_FO_HAS_ABOVE  16u
#define TMT_FO_UNORDERED  32u
#define TMT_FO_REACHED    64u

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

/* A site without operands (&& and ||, switched operators) has one thing to record. An operator in a hot
 * loop would take the lock on every round otherwise */
static inline bool fast_obs_reached(uint32_t site_id) {
  if (__builtin_expect(site_id >= TMT_RT_MAX_SITES, 0)) return false;
  if (__builtin_expect(atomic_load_explicit(&g_rt_flushed_atomic, memory_order_acquire) != 0, 0)) return false;
  if (__builtin_expect(atomic_load_explicit(&g_rt_fork_start_pending, memory_order_acquire) != 0, 0)) return false;
  tmt_fast_obs *arr = atomic_load_explicit(&g_fast_obs, memory_order_acquire);
  return arr && (atomic_load_explicit(&arr[site_id].flags, memory_order_acquire) & TMT_FO_REACHED) != 0;
}

static inline void fast_obs_reached_publish_locked(uint32_t site_id) {
  tmt_fast_obs *arr = atomic_load_explicit(&g_fast_obs, memory_order_relaxed);
  if (arr) atomic_store_explicit(&arr[site_id].flags, TMT_FO_REACHED, memory_order_release);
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
  if (!parse_dec_u32(fields[3], lens[3], &rule) || rule < 1u || rule > TMT_RULE_LAST) {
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

/* ---- System calls that no test double can replace ---- */

/* Each returns what the libc function of that name does, with errno set */
#if defined(__APPLE__)
/* The system library's own entry points for its internal use: other names than the ones a program
   defines or interposes */
extern int rt_sys_open(const char *, int, ...) __asm("_open$NOCANCEL");
extern ssize_t rt_sys_write(int, const void *, size_t) __asm("_write$NOCANCEL");
extern int rt_sys_close(int) __asm("_close$NOCANCEL");
extern int rt_sys_fcntl(int, int, ...) __asm("_fcntl$NOCANCEL");

static int rt_open_once(const char *path, int flags) { return rt_sys_open(path, flags, 0600); }
static ssize_t rt_write(int fd, const void *buf, size_t n) { return rt_sys_write(fd, buf, n); }
static int rt_close(int fd) { return rt_sys_close(fd); }
static int rt_dup_high(int fd) { return rt_sys_fcntl(fd, F_DUPFD_CLOEXEC, 3); }
static int rt_fstat(int fd, struct stat *st) { return fstat(fd, st); }
static int rt_flock(int fd, int how) { return flock(fd, how); }
static int rt_rename(const char *from, const char *to) { return renamex_np(from, to, 0); }
/* Lets the holder of the lock run, also when this thread has the higher priority */
static void rt_wait_a_little(void) { (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1); }

#elif defined(__linux__)
static long rt_syscall4(long nr, long a, long b, long c, long d) {
#if defined(__x86_64__) && !defined(__ILP32__)
  long r;
  register long r10 __asm__("r10") = d;
  __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
#elif defined(__aarch64__) && !defined(__ILP32__)
  register long x8 __asm__("x8") = nr;
  register long r __asm__("x0") = a;
  register long x1 __asm__("x1") = b;
  register long x2 __asm__("x2") = c;
  register long x3 __asm__("x3") = d;
  __asm__ volatile("svc 0" : "+r"(r) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory", "cc");
#else
  return syscall(nr, a, b, c, d);
#endif
#if (defined(__x86_64__) || defined(__aarch64__)) && !defined(__ILP32__)
  if (r < 0 && r >= -4095) {
    errno = (int)-r;
    return -1;
  }
  return r;
#endif
}

static int rt_open_once(const char *path, int flags) {
  return (int)rt_syscall4(SYS_openat, AT_FDCWD, (long)path, flags, 0600);
}
static ssize_t rt_read(int fd, void *buf, size_t n) { return rt_syscall4(SYS_read, fd, (long)buf, (long)n, 0); }
static ssize_t rt_write(int fd, const void *buf, size_t n) {
  return rt_syscall4(SYS_write, fd, (long)buf, (long)n, 0);
}
static int rt_close(int fd) { return (int)rt_syscall4(SYS_close, fd, 0, 0, 0); }
static int rt_dup_high(int fd) { return (int)rt_syscall4(SYS_fcntl, fd, F_DUPFD_CLOEXEC, 3, 0); }
static int rt_fstat(int fd, struct stat *st) {
#if (defined(__x86_64__) || defined(__aarch64__)) && !defined(__ILP32__)
  return (int)rt_syscall4(SYS_fstat, fd, (long)st, 0, 0); /* the kernel's layout is libc's here */
#else
  return fstat(fd, st);
#endif
}
static int rt_flock(int fd, int how) { return (int)rt_syscall4(SYS_flock, fd, how, 0, 0); }
static int rt_rename(const char *from, const char *to) {
#ifdef SYS_renameat
  return (int)rt_syscall4(SYS_renameat, AT_FDCWD, (long)from, AT_FDCWD, (long)to);
#else
  return rename(from, to);
#endif
}
static void rt_wait_a_little(void) {
#ifdef SYS_nanosleep
  long pause[2] = { 0, 50000 }; /* the kernel's timespec of this call: two longs */
  (void)rt_syscall4(SYS_nanosleep, (long)pause, 0, 0, 0);
#else
  struct timespec pause = { 0, 50000 };
  (void)nanosleep(&pause, NULL);
#endif
}

#else
static int rt_open_once(const char *path, int flags) { return open(path, flags, 0600); }
static ssize_t rt_write(int fd, const void *buf, size_t n) { return write(fd, buf, n); }
static int rt_close(int fd) { return close(fd); }
static int rt_dup_high(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 3); }
static int rt_fstat(int fd, struct stat *st) { return fstat(fd, st); }
static int rt_flock(int fd, int how) { return flock(fd, how); }
static int rt_rename(const char *from, const char *to) { return rename(from, to); }
static void rt_wait_a_little(void) {
  struct timespec pause = { 0, 50000 };
  (void)nanosleep(&pause, NULL);
}
#endif

static int rt_open(const char *path, int flags) {
  int fd;
  do { fd = rt_open_once(path, flags | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
  return fd;
}

static int write_all_fd(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    ssize_t n = rt_write(fd, p + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

/* Opens path with flags, writes buf and closes it */
static int write_file(const char *path, int flags, const char *buf, size_t len) {
  int fd = rt_open(path, O_WRONLY | flags);
  if (fd < 0) return -1;
  int wrc = write_all_fd(fd, buf, len);
  int crc = rt_close(fd);
  return (wrc == 0 && crc == 0) ? 0 : -1;
}

/* ---- Text without stdio (snprintf is not async-signal-safe) ---- */

typedef struct tmt_rt_text_s {
  size_t len;
  bool cut; /* something did not fit */
  char s[1280]; /* always ends in NUL */
} tmt_rt_text;

static void text_reset(tmt_rt_text *t) {
  t->len = 0;
  t->cut = false;
  t->s[0] = '\0';
}

static void text_str(tmt_rt_text *t, const char *str) {
  size_t n = strlen(str);
  if (n >= sizeof(t->s) - t->len) {
    t->cut = true;
    return;
  }
  memcpy(t->s + t->len, str, n + 1);
  t->len += n;
}

static void text_num(tmt_rt_text *t, uint64_t v, unsigned base, unsigned min_digits) {
  char digits[24];
  size_t at = sizeof(digits) - 1;
  digits[at] = '\0';
  unsigned n = 0;
  do {
    digits[--at] = "0123456789abcdef"[v % base];
    v /= base;
    n++;
  } while (v != 0 || n < min_digits);
  text_str(t, digits + at);
}

static void text_dec(tmt_rt_text *t, uint64_t v) { text_num(t, v, 10u, 1u); }
static void text_hex16(tmt_rt_text *t, uint64_t v) { text_num(t, v, 16u, 16u); }

/* "\t<v>" */
static void text_field(tmt_rt_text *t, uint64_t v) {
  text_str(t, "\t");
  text_dec(t, v);
}

static void text_field_hex(tmt_rt_text *t, uint64_t v) {
  text_str(t, "\t");
  text_hex16(t, v);
}

/* <trace dir>/<prefix><pid>-<addr>[-<seq>]<suffix>; false when it does not fit */
static bool trace_path(tmt_rt_text *t, const char *prefix, uint32_t seq, const char *suffix) {
  text_reset(t);
  text_str(t, g_rt.trace_dir);
  text_str(t, "/");
  text_str(t, prefix);
  text_dec(t, (uint64_t)g_rt.owner_pid);
  text_str(t, "-");
  text_num(t, (uint64_t)(uintptr_t)&g_rt, 16u, 1u);
  if (seq != TMT_NO_INSTANCE) {
    text_str(t, "-");
    text_dec(t, seq);
  }
  text_str(t, suffix);
  return !t->cut;
}

/* ---- The lock of slots[] ---- */

static uintptr_t rt_self(void) {
  uintptr_t self = (uintptr_t)pthread_self();
  return self ? self : 1u;
}

/* This thread holds the lock already: a signal handler interrupted it there (or jumped out) */
static bool rt_lock_is_mine(void) {
  return atomic_load_explicit(&g_rt.lock_owner, memory_order_relaxed) == rt_self();
}

/* Not when rt_lock_is_mine() */
static void rt_lock(void) {
  uintptr_t self = rt_self();
  for (unsigned tries = 0;; tries++) {
    uintptr_t none = 0;
    if (atomic_load_explicit(&g_rt.lock_owner, memory_order_relaxed) == 0 &&
        atomic_compare_exchange_weak_explicit(&g_rt.lock_owner, &none, self, memory_order_acquire,
                                              memory_order_relaxed)) {
      return;
    }
    if (tries >= 200u) rt_wait_a_little();
  }
}

static void rt_unlock(void) {
  atomic_store_explicit(&g_rt.lock_owner, 0, memory_order_release);
  atomic_signal_fence(memory_order_seq_cst);
}

/* ---- Status, start and event files ---- */

static int write_status_marker(const char *msg, size_t len) {
  int fd = g_rt.status_fd;
  if (fd < 0) return -1;
  /* Duplicate FD first so a concurrent thread closing/reusing the original FD number
     between fstat() and write() cannot redirect our marker to an unrelated file.
     Fall back to direct fstat+write only when EMFILE/ENFILE prevents duplication. */
  int dup_fd = rt_dup_high(fd);
  int target_fd = (dup_fd >= 0) ? dup_fd : fd;
  struct stat st;
  memset(&st, 0, sizeof(st));
  int rc = -1;
  if (rt_fstat(target_fd, &st) == 0 &&
      st.st_dev == g_rt.status_dev && st.st_ino == g_rt.status_ino) {
    rc = write_all_fd(target_fd, msg, len);
  }
  if (dup_fd >= 0) rt_close(dup_fd);
  return rc;
}

/* The trace of this process cannot be trusted: say so everywhere tmtc looks (the status log, whose
   descriptor is open already, stderr and a .fail file) */
static void report_failure(const char *marker, const char *what, const char *fail_suffix) {
  int why = errno;
  atomic_store_explicit(&g_rt.start_failed, 1u, memory_order_relaxed);
  (void)write_status_marker(marker, strlen(marker));
  tmt_rt_text t;
  text_reset(&t);
  text_str(&t, "[TMT_RT_ERR] ");
  text_str(&t, what);
  text_str(&t, " build=");
  text_hex16(&t, atomic_load_explicit(&g_rt.build_id, memory_order_relaxed));
  text_str(&t, " pid=");
  text_dec(&t, (uint64_t)g_rt.owner_pid);
  text_str(&t, " errno=");
  text_dec(&t, (uint64_t)why);
  text_str(&t, "\n");
  (void)write_all_fd(STDERR_FILENO, t.s, t.len);
  if (trace_path(&t, "err-", TMT_NO_INSTANCE, fail_suffix)) {
    (void)write_file(t.s, O_CREAT | O_TRUNC, marker, strlen(marker));
  }
}

static void open_status_fd(void) {
  if (g_rt.status_fd >= 0) return;
  tmt_rt_text path;
  int fd = trace_path(&path, "rt-status-", TMT_NO_INSTANCE, ".log") ? rt_open(path.s, O_CREAT | O_WRONLY | O_APPEND) : -1;
  if (fd >= 0 && fd <= 2) {
    int nfd = rt_dup_high(fd);
    if (nfd >= 0) {
      rt_close(fd);
      fd = nfd;
    }
  }
  struct stat st;
  memset(&st, 0, sizeof(st));
  /* Hold a shared flock across the root process and any un-exec'd fork children.
     O_CLOEXEC releases the child's reference on exec(), and process exit releases it on exit/_exit/SIGKILL.
     If an un-exec'd child is still alive when the parent exits, collect_trace_dir sees EWOULDBLOCK. */
  if (fd < 0 || rt_fstat(fd, &st) != 0 || rt_flock(fd, LOCK_SH | LOCK_NB) != 0) {
    if (fd >= 0) rt_close(fd);
    atomic_store_explicit(&g_rt.start_failed, 1u, memory_order_relaxed);
    return;
  }
  g_rt.status_fd = fd;
  g_rt.status_dev = st.st_dev;
  g_rt.status_ino = st.st_ino;
}

/* The program's short name, for the messages of tmtc ("femu_cli"): letters, digits and ._+- only */
static void program_name(char *out, size_t cap) {
  char raw[64] = "";
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
  const char *n = getprogname();
  for (size_t i = 0; n && n[i] && i + 1 < sizeof(raw); i++) raw[i] = n[i];
#elif defined(__linux__)
  int fd = rt_open("/proc/self/comm", O_RDONLY);
  if (fd >= 0) {
    ssize_t r = rt_read(fd, raw, sizeof(raw) - 1);
    raw[r > 0 ? r : 0] = '\0';
    rt_close(fd);
  }
#endif
  size_t k = 0;
  for (size_t i = 0; raw[i] && raw[i] != '\n' && k + 1 < cap && k < 32; i++) {
    char c = raw[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
              c == '_' || c == '+' || c == '-';
    out[k++] = ok ? c : '?';
  }
  if (k == 0) out[k++] = '?';
  out[k] = '\0';
}

/* PPID lets tmtc tell a process started by another traced one (whose missing .done is no worse
   than a fork child's) from one the test command started itself */
static void format_start_body(tmt_rt_text *t) {
  text_reset(t);
  text_str(t, "ABI ");
  text_dec(t, TMT_RT_ABI_VERSION);
  text_str(t, "\nBUILD ");
  text_hex16(t, atomic_load_explicit(&g_rt.build_id, memory_order_relaxed));
  text_str(t, "\nSITES ");
  text_dec(t, atomic_load_explicit(&g_rt.expected_sites, memory_order_relaxed));
  text_str(t, "\nPID ");
  text_dec(t, (uint64_t)g_rt.owner_pid);
  text_str(t, "\nFORKED ");
  text_dec(t, g_rt.is_fork_child);
  text_str(t, "\nPPID ");
  text_dec(t, (uint64_t)g_rt.parent_pid);
  text_str(t, "\nPROG ");
  text_str(t, g_rt.program);
  text_str(t, "\n");
}

/* Creates a new mod-*.start and returns its number, or TMT_NO_INSTANCE */
static uint32_t create_start_file(void) {
  tmt_rt_text t;
  for (uint32_t seq = 0; seq < 1024u; seq++) {
    if (!trace_path(&t, "mod-", seq, ".start")) break;
    int fd = rt_open(t.s, O_CREAT | O_EXCL | O_WRONLY);
    if (fd < 0) {
      if (errno == EEXIST) continue;
      break;
    }
    format_start_body(&t);
    int wrc = write_all_fd(fd, t.s, t.len);
    int crc = rt_close(fd);
    if (wrc != 0 || crc != 0) report_failure("START_WRITE_FAILED\n", "start_write_failed", ".fail");
    return seq;
  }
  report_failure("START_FAILED\n", "start_failed", ".fail");
  return TMT_NO_INSTANCE;
}

/* The number of this process's .start. A fork child gets its own at its first probe. Takes no lock:
   of two probes that come first at the same time (two threads, or a signal handler in the middle of
   the other's call) each creates one, and the one that is not kept is just a fork child's trace
   without .done, whose events tmtc reads all the same. */
static uint32_t ensure_instance(void) {
  uint32_t seq = atomic_load_explicit(&g_rt.instance_seq, memory_order_acquire);
  if (seq != TMT_NO_INSTANCE || !g_rt.is_fork_child || !g_rt.trace_dir[0] ||
      atomic_load_explicit(&g_rt.start_failed, memory_order_relaxed)) {
    return seq;
  }
  seq = create_start_file();
  if (seq == TMT_NO_INSTANCE) return seq;
  uint32_t none = TMT_NO_INSTANCE;
  (void)atomic_compare_exchange_strong_explicit(&g_rt.instance_seq, &none, seq, memory_order_acq_rel,
                                                memory_order_acquire);
  atomic_store_explicit(&g_rt_fork_start_pending, 0u, memory_order_release);
  return seq;
}

/* The bytes are the same whoever writes them, and the file is never truncated: two probes may do it
   at once */
static int emit_event_file(uint32_t seq, const char *suffix, const char *payload) {
  tmt_rt_text path;
  if (seq == TMT_NO_INSTANCE || !trace_path(&path, "ev-", seq, suffix)) return -1;
  return write_file(path.s, O_CREAT, payload, strlen(payload));
}

/* ---- Observations of baseline mode ---- */

/* The .done snapshot is frozen, or an observation is lost: disable baseline shortcuts. */
static void note_late_observation(void) {
  if (atomic_load_explicit(&g_rt_mode, memory_order_relaxed) != TMT_MODE_BASELINE || !g_rt.trace_dir[0]) return;
  if (atomic_exchange_explicit(&g_rt.post_flush_obs, 1u, memory_order_acq_rel) != 0u) return;
  static const char msg[] = "LATE_OBS\n";
  tmt_rt_text path;
  if (trace_path(&path, "rt-late-", TMT_NO_INSTANCE, ".log") &&
      write_file(path.s, O_CREAT | O_APPEND, msg, sizeof(msg) - 1) == 0) {
    return;
  }
  /* No descriptor left for a file of its own: the status log is open already */
  if (write_status_marker(msg, sizeof(msg) - 1) == 0) return;
  atomic_store_explicit(&g_rt.post_flush_obs, 0u, memory_order_release);
}

/* The caller holds the lock */
static void apply_observation(const tmt_rt_obs *o) {
  if (g_rt.flushed) {
    note_late_observation();
    return;
  }
  (void)ensure_instance();
  if (o->site_id >= TMT_RT_MAX_SITES) {
    atomic_fetch_add_explicit(&g_rt.overflow_sites, 1ULL, memory_order_relaxed);
    return;
  }
  tmt_rt_slot *s = &g_rt.slots[o->site_id];
  if (o->dom >= TMT_DOM_I32 && o->dom <= TMT_DOM_U64) {
    tmt_rt_slot_record_u64(s, o->dom, o->op, o->lhs, o->rhs);
    fast_obs_u64_publish_locked(o->site_id, s);
  } else {
    s->reached = 1;
    if (s->count < UINT64_MAX) s->count++;
    s->dom = o->dom;
    s->op = o->op;
    s->order_mask |= o->mask;
    if (o->mask == TMT_MASK_EQ) s->has_eq = 1;
  }
  if (o->site_id + 1u > g_rt.max_touched_site) g_rt.max_touched_site = o->site_id + 1u;
  if (o->dom == 0u) fast_obs_reached_publish_locked(o->site_id);
}

/* The caller is a signal handler on a thread that holds the lock */
static void defer_observation(const tmt_rt_obs *o) {
  for (uint32_t i = 0; i < TMT_DEFERRED_MAX; i++) {
    uint32_t expected = TMT_DEFERRED_FREE;
    if (atomic_compare_exchange_strong_explicit(&g_deferred[i].state, &expected, TMT_DEFERRED_WRITING,
                                                memory_order_acquire, memory_order_relaxed)) {
      g_deferred[i].obs = *o;
      atomic_store_explicit(&g_deferred[i].state, TMT_DEFERRED_READY, memory_order_release);
      atomic_store_explicit(&g_deferred_any, 1u, memory_order_release);
      return;
    }
  }
  note_late_observation(); /* no room: tmtc then replays every mutant instead of trusting the baseline */
}

/* The caller holds the lock */
static void apply_deferred(void) {
  if (!atomic_load_explicit(&g_deferred_any, memory_order_relaxed)) return;
  (void)atomic_exchange_explicit(&g_deferred_any, 0u, memory_order_acquire);
  for (uint32_t i = 0; i < TMT_DEFERRED_MAX; i++) {
    /* One still being written belongs to a handler on another thread, which sets the flag again */
    if (atomic_load_explicit(&g_deferred[i].state, memory_order_acquire) != TMT_DEFERRED_READY) continue;
    tmt_rt_obs o = g_deferred[i].obs;
    atomic_store_explicit(&g_deferred[i].state, TMT_DEFERRED_FREE, memory_order_release);
    apply_observation(&o);
  }
}

/* Releases the lock. A handler that ran until then deferred its observations: record them */
static void unlock_and_settle(void) {
  rt_unlock();
  while (atomic_load_explicit(&g_deferred_any, memory_order_relaxed)) {
    rt_lock();
    apply_deferred();
    rt_unlock();
  }
}

/* ---- The .done file ---- */

typedef struct tmt_rt_out_s {
  int fd;
  bool failed;
  size_t used;
  uint64_t hash;
  char buf[2048];
} tmt_rt_out;

static void out_drain(tmt_rt_out *out) {
  if (out->used > 0 && write_all_fd(out->fd, out->buf, out->used) != 0) out->failed = true;
  out->used = 0;
}

static void out_line(tmt_rt_out *out, const tmt_rt_text *line) {
  out->hash = fnv1a_update(out->hash, line->s, line->len);
  if (line->cut) out->failed = true;
  if (line->len > sizeof(out->buf) - out->used) out_drain(out);
  memcpy(out->buf + out->used, line->s, line->len);
  out->used += line->len;
}

static void out_slot(tmt_rt_out *out, uint32_t site_id, const tmt_rt_slot *s) {
  tmt_rt_text t;
  text_reset(&t);
  text_str(&t, "S");
  text_field(&t, site_id);
  text_field(&t, s->dom);
  text_field(&t, s->op);
  text_field(&t, s->count);
  text_field(&t, s->order_mask);
  text_field(&t, s->has_below);
  text_field_hex(&t, s->max_below);
  text_field(&t, s->has_eq);
  text_field(&t, s->has_above);
  text_field_hex(&t, s->min_above);
  text_field(&t, s->rhs_const);
  text_field_hex(&t, s->last_rhs);
  text_field(&t, s->overflow_hit);
  text_field(&t, s->reached);
  text_field(&t, s->diverged);
  text_str(&t, "\n");
  out_line(out, &t);
}

static void tmt_rt_flush(void) {
  if (!g_rt.trace_dir[0]) return;
  /* exit() in a signal handler that interrupted a probe: that probe never goes on, and waiting for
     it would hang. What it was recording may be incomplete */
  bool interrupted_probe = rt_lock_is_mine();
  if (!interrupted_probe) rt_lock();
  if (g_rt.flushed) {
    if (!interrupted_probe) rt_unlock();
    return;
  }
  apply_deferred();
  g_rt.flushed = 1;
  atomic_store_explicit(&g_rt_flushed_atomic, 1u, memory_order_release);
  /* No one changes slots[] from here on (apply_observation) */
  unlock_and_settle();
  if (interrupted_probe) note_late_observation();

  uint32_t seq = atomic_load_explicit(&g_rt.instance_seq, memory_order_acquire);
  if (seq == TMT_NO_INSTANCE) return;
  tmt_rt_text tmp_path, done_path;
  if (!trace_path(&tmp_path, "mod-", seq, ".done.tmp") || !trace_path(&done_path, "mod-", seq, ".done")) return;

  tmt_rt_out out;
  out.fd = rt_open(tmp_path.s, O_CREAT | O_WRONLY | O_TRUNC);
  if (out.fd < 0) return;
  out.failed = false;
  out.used = 0;
  out.hash = 14695981039346656037ULL;
  uint64_t emitted = 0;
  tmt_rt_text t;
  text_reset(&t);
  text_str(&t, "HDR");
  text_field(&t, TMT_RT_ABI_VERSION);
  text_field_hex(&t, atomic_load_explicit(&g_rt.build_id, memory_order_relaxed));
  text_field(&t, g_rt.mutant.invalid);
  text_str(&t, "\n");
  out_line(&out, &t);

  if (atomic_load_explicit(&g_rt_mode, memory_order_relaxed) == TMT_MODE_REPLAY) {
    uint8_t seen = atomic_load_explicit(&g_rt.target_seen, memory_order_acquire);
    if (seen & TMT_EV_REACHED) {
      tmt_rt_slot target;
      memset(&target, 0, sizeof(target));
      target.reached = 1;
      target.count = 1;
      target.dom = atomic_load_explicit(&g_rt.target_dom, memory_order_relaxed);
      target.op = atomic_load_explicit(&g_rt.target_op, memory_order_relaxed);
      target.diverged = (seen & TMT_EV_DIVERGED) ? 1 : 0;
      target.overflow_hit = (seen & TMT_EV_OVERFLOW) ? 1 : 0;
      out_slot(&out, atomic_load_explicit(&g_rt_active_site, memory_order_relaxed), &target);
      emitted++;
    }
  } else {
    for (uint32_t i = 0; i < g_rt.max_touched_site && i < TMT_RT_MAX_SITES; i++) {
      const tmt_rt_slot *s = &g_rt.slots[i];
      if (!s->reached && s->count == 0) continue;
      out_slot(&out, i, s);
      emitted++;
    }
  }

  uint64_t body_hash = out.hash;
  text_reset(&t);
  text_str(&t, "END");
  text_field(&t, emitted);
  text_field_hex(&t, body_hash);
  text_field(&t, atomic_load_explicit(&g_rt.overflow_sites, memory_order_relaxed));
  text_field(&t, 0); /* observations skipped in a nested probe: none is any more */
  text_field(&t, atomic_load_explicit(&g_rt.start_failed, memory_order_relaxed));
  text_str(&t, "\n");
  out_line(&out, &t);
  out_drain(&out);
  if (rt_close(out.fd) != 0) out.failed = true;
  if (!out.failed) (void)rt_rename(tmp_path.s, done_path.s);
}

/* ---- Fork, initialization ---- */

static void tmt_rt_atfork_prepare(void) {
  if (rt_lock_is_mine()) g_rt.nested_forks++; /* fork() in a signal handler that interrupted a probe */
  else rt_lock();
}

static void tmt_rt_atfork_parent(void) {
  if (g_rt.nested_forks > 0) g_rt.nested_forks--;
  else unlock_and_settle();
}

static void tmt_rt_atfork_child(void) {
  uint32_t clear_n = g_rt.max_touched_site;
  if (clear_n > TMT_RT_MAX_SITES) clear_n = TMT_RT_MAX_SITES;
  if (clear_n > 0) {
    memset(g_rt.slots, 0, sizeof(tmt_rt_slot) * (size_t)clear_n);
    tmt_fast_obs *arr = atomic_load_explicit(&g_fast_obs, memory_order_relaxed);
    if (arr) memset(arr, 0, sizeof(tmt_fast_obs) * (size_t)clear_n);
  }
  for (uint32_t i = 0; i < TMT_DEFERRED_MAX; i++) {
    atomic_store_explicit(&g_deferred[i].state, TMT_DEFERRED_FREE, memory_order_relaxed);
  }
  atomic_store_explicit(&g_deferred_any, 0u, memory_order_relaxed);
  g_rt.max_touched_site = 0;
  atomic_store_explicit(&g_rt.overflow_sites, 0ULL, memory_order_relaxed);
  atomic_store_explicit(&g_rt.target_seen, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_rt.target_published, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_rt.post_flush_obs, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_rt_flushed_atomic, 0u, memory_order_relaxed);
  atomic_store_explicit(&g_rt.start_failed, 0u, memory_order_relaxed);
  g_rt.flushed = 0;
  g_rt.is_fork_child = 1;
  g_rt.parent_pid = g_rt.owner_pid;
  g_rt.owner_pid = getpid();
  atomic_store_explicit(&g_rt.instance_seq, TMT_NO_INSTANCE, memory_order_relaxed);
  /* Lazy .start emission: defer creating mod-*.start (FORKED 1) until this child
     actually reaches an instrumented probe, so fork()+exec()/_exit() helpers that
     never touch instrumented code do not disable baseline shortcuts. */
  atomic_store_explicit(&g_rt_fork_start_pending, g_rt.trace_dir[0] ? 1u : 0u, memory_order_relaxed);
  /* The probe a handler interrupted goes on in the child too, and releases the lock itself */
  if (g_rt.nested_forks > 0) g_rt.nested_forks--;
  else rt_unlock();
}

static void tmt_rt_init_once(void) {
  g_rt.owner_pid = getpid();
  g_rt.parent_pid = getppid();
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
    program_name(g_rt.program, sizeof(g_rt.program));
    open_status_fd();
    atomic_store_explicit(&g_rt.instance_seq, create_start_file(), memory_order_release);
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
  if (rt_lock_is_mine()) return; /* dlopen() in a signal handler: not a place to register from */
  rt_lock();
  if (atomic_load_explicit(&g_rt.build_id, memory_order_relaxed) == 0) {
    atomic_store_explicit(&g_rt.expected_sites, site_count, memory_order_relaxed);
    atomic_store_explicit(&g_rt.build_id, build_id, memory_order_relaxed);
    uint32_t seq = atomic_load_explicit(&g_rt.instance_seq, memory_order_acquire);
    tmt_rt_text path, body;
    if (g_rt.trace_dir[0] && seq != TMT_NO_INSTANCE && trace_path(&path, "mod-", seq, ".start")) {
      /* Rewrite start file with registered build_id so parent sees exact build_id. */
      format_start_body(&body);
      (void)write_file(path.s, O_TRUNC, body.s, body.len);
    }
  }
  unlock_and_settle();
}

static int mutant_matches(uint32_t site_id) {
  uint64_t registered = atomic_load_explicit(&g_rt.build_id, memory_order_relaxed);
  return g_rt.mutant.active && !g_rt.mutant.invalid &&
         g_rt.mutant.site_id == site_id &&
         (g_rt.mutant.build_id == 0 || registered == 0 || g_rt.mutant.build_id == registered);
}

/* A site number beyond the table, in replay mode */
static void note_site_overflow(void) {
  (void)ensure_instance();
  atomic_fetch_add_explicit(&g_rt.overflow_sites, 1ULL, memory_order_relaxed);
}

/* Lock-free, so that it is the same in a signal handler, whatever the handler interrupted */
static void record_replay_target(uint32_t site_id, uint32_t dom, uint32_t op,
                                 int did_diverge, uint8_t overflow_hit) {
  static const struct { uint8_t bit; const char *suffix, *payload, *failure; } k_events[] = {
    { TMT_EV_REACHED, ".reached", "R\n", "event_failed suffix=reached" },
    { TMT_EV_DIVERGED, ".diverged", "D\n", "event_failed suffix=diverged" },
    { TMT_EV_OVERFLOW, ".overflow", "O\n", "event_failed suffix=overflow" },
  };
  uint8_t need = (uint8_t)(TMT_EV_REACHED | (did_diverge ? TMT_EV_DIVERGED : 0u) | (overflow_hit ? TMT_EV_OVERFLOW : 0u));
  uint8_t have = atomic_load_explicit(&g_rt.target_published, memory_order_acquire);
  if (__builtin_expect((have & need) == need, 1)) return;
  if (site_id >= TMT_RT_MAX_SITES) {
    note_site_overflow();
    return;
  }
  int saved_errno = errno;
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  atomic_store_explicit(&g_rt.target_dom, dom, memory_order_relaxed);
  atomic_store_explicit(&g_rt.target_op, op, memory_order_relaxed);
  (void)atomic_fetch_or_explicit(&g_rt.target_seen, need, memory_order_release);
  /* Event files remain authoritative even for probes first reached after flush. They are written
     BEFORE the flags are published, so no concurrent thread can return from its probe and
     _exit/exec before they are there. */
  uint8_t published = need;
  if (g_rt.trace_dir[0]) {
    uint32_t seq = ensure_instance();
    for (size_t i = 0; i < sizeof(k_events) / sizeof(k_events[0]); i++) {
      if (!(need & k_events[i].bit) || (have & k_events[i].bit)) continue;
      if (emit_event_file(seq, k_events[i].suffix, k_events[i].payload) != 0) {
        report_failure("EVENT_FAILED\n", k_events[i].failure, "-ev.fail");
        published = (uint8_t)(published & ~k_events[i].bit);
      }
    }
  }
  (void)atomic_fetch_or_explicit(&g_rt.target_published, published, memory_order_release);
  (void)pthread_setcancelstate(old_cancel, NULL);
  errno = saved_errno;
}

static void record_observation(const tmt_rt_obs *o) {
  int saved_errno = errno;
  if (rt_lock_is_mine()) {
    defer_observation(o);
    errno = saved_errno;
    return;
  }
  int old_cancel = PTHREAD_CANCEL_ENABLE;
  (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
  rt_lock();
  apply_observation(o);
  apply_deferred();
  unlock_and_settle();
  (void)pthread_setcancelstate(old_cancel, NULL);
  errno = saved_errno;
}

static inline void record_baseline_u64(uint32_t site_id, uint32_t dom, uint32_t op,
                                       uint64_t lrank, uint64_t rrank) {
  if (__builtin_expect(fast_obs_u64_subsumed(site_id, lrank, rrank), 1)) {
    return;
  }
  record_observation(&(tmt_rt_obs){ .site_id = site_id, .dom = dom, .op = op, .lhs = lrank, .rhs = rrank });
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
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_I32, op, tmt_rt_rank_i64((int64_t)lhs), tmt_rt_rank_i64((int64_t)rhs));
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
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_U32, op, (uint64_t)lhs, (uint64_t)rhs);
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
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_I64, op, tmt_rt_rank_i64(lhs), tmt_rt_rank_i64(rhs));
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
    return res;
  }

  record_baseline_u64(site_id, TMT_DOM_U64, op, lhs, rhs);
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

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    if (mutant_matches(site_id)) {
      if (g_rt.mutant.rule == TMT_RULE_CMP_BOUNDARY || g_rt.mutant.rule == TMT_RULE_CMP_NEGATION) {
        res = eval_f64_op(g_rt.mutant.op_or_mode, lhs, rhs);
      }
      record_replay_target(site_id, TMT_DOM_F64, op, res != orig, 0);
    }
    return res;
  }

  uint32_t mask = 0;
  if (isnan(lhs) || isnan(rhs)) mask = TMT_MASK_UNORDERED;
  else if (lhs < rhs) mask = TMT_MASK_BELOW;
  else if (lhs == rhs) mask = TMT_MASK_EQ;
  else mask = TMT_MASK_ABOVE;

  record_observation(&(tmt_rt_obs){ .site_id = site_id, .dom = TMT_DOM_F64, .op = op, .mask = mask });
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

  if (mode == TMT_MODE_REPLAY) {
    int res = orig;
    if (mutant_matches(site_id)) {
      if (g_rt.mutant.rule == TMT_RULE_CMP_NEGATION) {
        uint32_t mop = g_rt.mutant.op_or_mode;
        res = (mop == TMT_OP_EQ) ? (lhs == rhs ? 1 : 0) : (mop == TMT_OP_NE ? (lhs != rhs ? 1 : 0) : orig);
      }
      record_replay_target(site_id, TMT_DOM_PTR, op, res != orig, 0);
    }
    return res;
  }

  record_observation(&(tmt_rt_obs){ .site_id = site_id, .dom = TMT_DOM_PTR, .op = op,
                                    .mask = (lhs == rhs) ? TMT_MASK_EQ : TMT_MASK_ABOVE });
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

  if (mode == TMT_MODE_REPLAY) {
    if (mutant_matches(site_id)) {
      record_replay_target(site_id, 0u, 0u, 0, 0);
      return g_rt.mutant.op_or_mode;
    }
    return 0u;
  }

  if (__builtin_expect(fast_obs_reached(site_id), 1)) return 0u;
  record_observation(&(tmt_rt_obs){ .site_id = site_id });
  return 0u;
}

/* The selected site's mutant gave another value than the source would have. The site was reached before
 * (tmt_rt_logic_mode returned its mode) */
void tmt_rt_mark_diverged(uint32_t site_id) {
  if (mutant_matches(site_id)) record_replay_target(site_id, 0u, 0u, 1, 0);
}

int tmt_rt_truth(uint32_t site_id, int v) {
  uint32_t mode = tmt_rt_logic_mode(site_id);
  if (mode == 0u) return v;
  int next = tmt_rt_truth_next(mode, v);
  if ((next != 0) != (v != 0)) tmt_rt_mark_diverged(site_id);
  return next;
}

void tmt_rt_mark_reached(uint32_t site_id) {
  (void)tmt_rt_logic_mode(site_id);
}
