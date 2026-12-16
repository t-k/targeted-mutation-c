#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif

/* Stopping a command with everything it started, also what moved to a process group of its own (a
   tmtc run by the tests of another one does that for each command), and also when tmtc itself is
   killed. What a command that ended by itself left running is the project's own: not touched.
   A process that leaves its parent behind (a daemon) between two looks is not found. */

#include "tmt_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#include <sys/time.h>
#else
#include <sys/syscall.h>
#endif

typedef struct {
  pid_t pid, ppid, pgid;
  uint64_t start; /* macOS: microseconds since 1970; Linux: clock ticks since boot */
  bool zombie, stopped;
} proc_row;

#ifndef __APPLE__
static long g_ticks = 100;
#endif

/* The time as proc_row.start counts it (no more than clock_gettime: called between fork and exec) */
static uint64_t start_clock(void) {
#ifdef __APPLE__
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (uint64_t)tv.tv_sec * 1000000u + (uint64_t)tv.tv_usec;
#else
  struct timespec ts;
  clock_gettime(CLOCK_BOOTTIME, &ts);
  return (uint64_t)ts.tv_sec * (uint64_t)g_ticks + (uint64_t)ts.tv_nsec * (uint64_t)g_ticks / 1000000000u;
#endif
}

#ifdef __APPLE__
static proc_row row_from(const struct kinfo_proc *k) {
  return (proc_row){
    .pid = k->kp_proc.p_pid, .ppid = k->kp_eproc.e_ppid, .pgid = k->kp_eproc.e_pgid,
    .start = (uint64_t)k->kp_proc.p_starttime.tv_sec * 1000000u + (uint64_t)k->kp_proc.p_starttime.tv_usec,
    .zombie = k->kp_proc.p_stat == SZOMB, .stopped = k->kp_proc.p_stat == SSTOP,
  };
}
#endif

static bool look_up(pid_t pid, proc_row *row) {
#ifdef __APPLE__
  int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
  struct kinfo_proc k;
  size_t len = sizeof(k);
  if (sysctl(mib, 4, &k, &len, NULL, 0) != 0 || len < sizeof(k) || k.kp_proc.p_pid != pid) return false;
  *row = row_from(&k);
  return true;
#else
  char path[64], buf[1024];
  snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t got = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (got <= 0) return false;
  buf[got] = '\0';
  char *p = strrchr(buf, ')'); /* the name before it may hold anything */
  char state;
  int ppid, pgid;
  unsigned long long start;
  if (!p || sscanf(p + 1, " %c %d %d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu",
                   &state, &ppid, &pgid, &start) != 4) return false;
  *row = (proc_row){ .pid = pid, .ppid = (pid_t)ppid, .pgid = (pid_t)pgid, .start = start,
                     .zombie = state == 'Z' || state == 'X', .stopped = state == 'T' || state == 't' };
  return true;
#endif
}

/* Every process, NULL when the table cannot be read */
static proc_row *process_table(size_t *count) {
  *count = 0;
#ifdef __APPLE__
  int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
  for (int tries = 0; tries < 5; tries++) {
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0) return NULL;
    len += len / 4; /* some may start meanwhile */
    struct kinfo_proc *all = (struct kinfo_proc *)malloc(len);
    if (!all) return NULL;
    if (sysctl(mib, 4, all, &len, NULL, 0) != 0) {
      int why = errno;
      free(all);
      if (why == ENOMEM) continue;
      return NULL;
    }
    size_t n = len / sizeof(*all);
    proc_row *rows = (proc_row *)malloc((n + 1) * sizeof(*rows));
    for (size_t i = 0; rows && i < n; i++) rows[i] = row_from(&all[i]);
    free(all);
    if (rows) *count = n;
    return rows;
  }
  return NULL;
#else
  DIR *d = opendir("/proc");
  if (!d) return NULL;
  proc_row *rows = NULL;
  size_t cap = 0;
  for (struct dirent *e; (e = readdir(d)) != NULL;) {
    proc_row row;
    if (!isdigit((unsigned char)e->d_name[0]) || !look_up((pid_t)atol(e->d_name), &row)) continue;
    if (*count == cap) {
      size_t ncap = cap ? cap * 2 : 256;
      proc_row *grown = (proc_row *)realloc(rows, ncap * sizeof(*grown));
      if (!grown) break;
      rows = grown;
      cap = ncap;
    }
    rows[(*count)++] = row;
  }
  closedir(d);
  return rows;
#endif
}

/* Whether p still runs: its pid may name another process by now */
static bool still_runs(const tmt_proc_id *p, proc_row *row) {
  return look_up(p->pid, row) && !row->zombie && row->start == p->start;
}

/* Signal that very process. Linux: a pidfd keeps naming it between the look and the signal */
static void signal_process(const tmt_proc_id *p, int sig) {
  proc_row row;
#if !defined(__APPLE__) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
  int fd = (int)syscall(SYS_pidfd_open, p->pid, 0);
  if (fd >= 0) {
    if (still_runs(p, &row)) (void)syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0);
    close(fd);
    return;
  }
  if (errno == ESRCH) return;
#endif
  if (still_runs(p, &row)) kill(p->pid, sig);
}

static bool tree_has(const tmt_proc_tree *tree, const proc_row *row) {
  for (size_t k = 0; k < tree->count; k++) {
    if (tree->items[k].pid == row->pid && tree->items[k].start == row->start) return true;
  }
  return false;
}

/* Add the process root, its group, what runs below it, and below those already in the tree. root
   must be known to be the command's still. True when any was new */
bool tmt_proc_tree_add(tmt_proc_tree *tree, pid_t root) {
  size_t n = 0, before = tree->count;
  proc_row *rows = process_table(&n);
  for (bool more = rows != NULL; more;) {
    more = false;
    for (size_t i = 0; i < n; i++) {
      if (rows[i].zombie || rows[i].pid <= 1 || rows[i].pid == getpid() || tree_has(tree, &rows[i])) continue;
      bool below = root > 0 && (rows[i].pid == root || rows[i].pgid == root || rows[i].ppid == root);
      for (size_t k = 0; k < n && !below; k++) {
        below = rows[k].pid == rows[i].ppid && !rows[k].zombie && tree_has(tree, &rows[k]);
      }
      if (!below) continue;
      if (tree->count == tree->cap) {
        size_t ncap = tree->cap ? tree->cap * 2 : 16;
        tmt_proc_id *grown = (tmt_proc_id *)realloc(tree->items, ncap * sizeof(*grown));
        if (!grown) break;
        tree->items = grown;
        tree->cap = ncap;
      }
      tree->items[tree->count++] = (tmt_proc_id){ .pid = rows[i].pid, .start = rows[i].start };
      more = true;
    }
  }
  free(rows);
  return tree->count > before;
}

/* Send sig (0: none) to those still running, aside from the group skip, which the caller signals as
   one: none gets it twice. Returns how many run, those of the group too */
size_t tmt_proc_tree_signal(const tmt_proc_tree *tree, int sig, pid_t skip) {
  size_t running = 0;
  for (size_t i = 0; i < tree->count; i++) {
    proc_row row;
    if (!still_runs(&tree->items[i], &row)) continue;
    running++;
    if (sig != 0 && (skip <= 0 || row.pgid != skip)) signal_process(&tree->items[i], sig);
  }
  return running;
}

/* Kill the tree, and the group pgid unless it is 0 (then root may be gone, and its number another's).
   They are stopped first, and looked for until all are: none starts another one unseen */
void tmt_proc_tree_kill(tmt_proc_tree *tree, pid_t pgid) {
  if (pgid > 0) kill(-pgid, SIGSTOP);
  for (int round = 0; round < 50; round++) {
    bool settled = !tmt_proc_tree_add(tree, pgid);
    for (size_t i = 0; i < tree->count; i++) {
      proc_row row;
      if (!still_runs(&tree->items[i], &row) || row.stopped) continue;
      signal_process(&tree->items[i], SIGSTOP);
      settled = false;
    }
    if (settled) break;
    poll(NULL, 0, 2);
  }
  (void)tmt_proc_tree_signal(tree, SIGKILL, 0);
  if (pgid > 0) kill(-pgid, SIGKILL);
}

void tmt_proc_tree_free(tmt_proc_tree *tree) {
  free(tree->items);
  memset(tree, 0, sizeof(*tree));
}

/* ---- the guard: a process that outlives tmtc for as long as it takes to stop its commands ---- */

static int g_guard_fd = -1;

typedef struct {
  pid_t pid;
  int running;  /* 1: started, 0: ended */
  uint64_t now; /* start_clock: a process that started later is another one */
} guard_note;

#define GUARD_GRACE_SEC 3.0

/* Stop the commands still running. One that ended by itself is left alone with what it left, and so
   is whatever has its number now */
static void guard_stop(const tmt_proc_id *commands, size_t n) {
  tmt_proc_tree tree = {0};
  for (size_t i = 0; i < n; i++) {
    proc_row row;
    if (still_runs(&commands[i], &row)) tmt_proc_tree_add(&tree, commands[i].pid);
  }
  (void)tmt_proc_tree_signal(&tree, SIGTERM, 0);
  double start = tmt_now_sec();
  while (tmt_proc_tree_signal(&tree, 0, 0) > 0 && tmt_now_sec() - start < GUARD_GRACE_SEC) {
    poll(NULL, 0, 20);
    tmt_proc_tree_add(&tree, 0);
  }
  if (tmt_proc_tree_signal(&tree, 0, 0) > 0) tmt_proc_tree_kill(&tree, 0);
  tmt_proc_tree_free(&tree);
}

static void guard_main(int fd, const tmt_proc_id *tmtc) {
  tmt_proc_id *commands = NULL;
  size_t n = 0, cap = 0;
  for (bool dead = false;;) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int ready = poll(&pfd, 1, dead ? 50 : 1000);
    if (ready < 0 && errno == EINTR) continue;
    if (ready <= 0) {
      /* The pipe alone does not tell: a child stopped before exec holds it open */
      proc_row row;
      dead = dead || !still_runs(tmtc, &row);
      if (!dead) continue;
      guard_stop(commands, n);
      n = 0;
      continue;
    }
    guard_note note;
    ssize_t got = read(fd, &note, sizeof(note)); /* whole: shorter than PIPE_BUF */
    if (got < 0 && errno == EINTR) continue;
    if (got != (ssize_t)sizeof(note)) break; /* tmtc is gone, and no child is left before exec */
    for (size_t i = 0; i < n; i++) if (commands[i].pid == note.pid) commands[i--] = commands[--n];
    proc_row row;
    if (!note.running || !look_up(note.pid, &row) || row.start > note.now) continue;
    if (n == cap) {
      size_t ncap = cap ? cap * 2 : 64;
      tmt_proc_id *grown = (tmt_proc_id *)realloc(commands, ncap * sizeof(*grown));
      if (!grown) continue;
      commands = grown;
      cap = ncap;
    }
    commands[n++] = (tmt_proc_id){ .pid = row.pid, .start = row.start };
  }
  guard_stop(commands, n);
  free(commands);
}

/* Close every descriptor but a and b */
static void close_others(int a, int b) {
  DIR *d = opendir("/dev/fd");
  if (d) {
    int fds[256];
    size_t n;
    do { /* closing while reading the directory could skip some */
      n = 0;
      rewinddir(d);
      for (struct dirent *e; n < 256 && (e = readdir(d)) != NULL;) {
        int fd = isdigit((unsigned char)e->d_name[0]) ? atoi(e->d_name) : -1;
        if (fd >= 0 && fd != a && fd != b && fd != dirfd(d) && fcntl(fd, F_GETFD) != -1) fds[n++] = fd;
      }
      for (size_t i = 0; i < n; i++) close(fds[i]);
    } while (n == 256);
    closedir(d);
    return;
  }
  long max = sysconf(_SC_OPEN_MAX);
  for (int fd = 0; fd < (max > 0 && max < 65536 ? (int)max : 65536); fd++) if (fd != a && fd != b) close(fd);
}

/* Before any thread starts. False when there is none: the run goes on as it is */
bool tmt_guard_start(void) {
  if (g_guard_fd >= 0) return true;
  proc_row self;
  int notes[2], ready[2];
#ifndef __APPLE__
  long ticks = sysconf(_SC_CLK_TCK);
  if (ticks > 0) g_ticks = ticks;
#endif
  if (!look_up(getpid(), &self) || pipe(notes) != 0) return false;
  if (pipe(ready) != 0) {
    close(notes[0]);
    close(notes[1]);
    return false;
  }
  for (int i = 0; i < 2; i++) {
    fcntl(notes[i], F_SETFD, FD_CLOEXEC);
    fcntl(ready[i], F_SETFD, FD_CLOEXEC);
  }
  fflush(NULL);
  pid_t pid = fork();
  if (pid == 0) {
    /* A session of its own, and no child of tmtc: what stops tmtc, or the tree it is in, must not
       stop the guard */
    setsid();
    if (fork() != 0) _exit(0); /* when it failed, nobody says ready */
    static const int ignored[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE };
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) signal(ignored[i], SIG_IGN);
    if (chdir("/") != 0) { /* it stays where it is */ }
    /* None of tmtc's descriptors: whoever reads its output waits for the last one to close */
    int in = fcntl(notes[0], F_DUPFD_CLOEXEC, 3), say = fcntl(ready[1], F_DUPFD_CLOEXEC, 3);
    if (in < 0 || say < 0) _exit(1);
    close_others(in, say);
    for (int null = open("/dev/null", O_RDWR); null >= 0 && null < 2;) null = dup(null);
    if (write(say, "", 1) != 1) _exit(1);
    close(say);
    guard_main(in, &(tmt_proc_id){ .pid = self.pid, .start = self.start });
    _exit(0);
  }
  close(notes[0]);
  close(ready[1]);
  if (pid > 0) while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
  char byte;
  ssize_t got;
  do { got = read(ready[0], &byte, 1); } while (got < 0 && errno == EINTR);
  close(ready[0]);
  if (got != 1) {
    close(notes[1]);
    return false;
  }
  g_guard_fd = notes[1];
  return true;
}

static void guard_tell(pid_t pid, int running) {
  if (g_guard_fd < 0) return;
  guard_note note;
  memset(&note, 0, sizeof(note));
  note.pid = pid;
  note.running = running;
  note.now = start_clock();
  ssize_t w;
  do { w = write(g_guard_fd, &note, sizeof(note)); } while (w < 0 && errno == EINTR);
}

/* In the child, between setpgid and exec (it calls only what is safe there): said by the process
   itself, it is known however soon tmtc dies */
void tmt_guard_started(void) { guard_tell(getpid(), 1); }

/* In tmtc, before the ended process is reaped: until then its number is no other's */
void tmt_guard_ended(pid_t pid) { guard_tell(pid, 0); }
