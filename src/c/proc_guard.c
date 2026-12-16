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
#include <libproc.h>
#include <sys/sysctl.h>
#else
#include <sys/syscall.h>
#endif

typedef struct {
  pid_t pid, ppid, pgid;
  uint64_t start; /* macOS: microseconds since 1970; Linux: clock ticks since boot */
  bool zombie, stopped;
} proc_row;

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

/* Whether /proc tells of the same processes as kill(): not when it is missing, or another PID namespace's */
static bool table_is_ours(void) {
#ifdef __APPLE__
  return true;
#else
  char self[32];
  ssize_t n = readlink("/proc/self", self, sizeof(self) - 1);
  if (n <= 0) return false;
  self[n] = '\0';
  return atol(self) == (long)getpid();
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
  DIR *d = table_is_ours() ? opendir("/proc") : NULL;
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

/* Signal that very process. Linux: a pidfd keeps naming it between the look and the signal. macOS has
   no such thing: the look comes right before the signal */
static void signal_process(const tmt_proc_id *p, int sig) {
  proc_row row;
#if !defined(__APPLE__) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
  int fd = (int)syscall(SYS_pidfd_open, p->pid, 0);
  if (fd >= 0) {
    if (still_runs(p, &row)) (void)syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0);
    close(fd);
    return;
  }
  if (errno != ENOSYS && errno != EPERM) return; /* EPERM: an older container's filter */
#endif
  if (still_runs(p, &row)) kill(p->pid, sig);
}

static bool tree_has(const tmt_proc_tree *tree, const proc_row *row) {
  for (size_t k = 0; k < tree->count; k++) {
    if (tree->items[k].pid == row->pid && tree->items[k].start == row->start) return true;
  }
  return false;
}

/* Add the process root, its group, what runs below it, and below those already in the tree. The
   number must be the command's still: it is while the command is not reaped, or its guard is in the
   group (no process gets the number of a group that exists). True when any was new */
bool tmt_proc_tree_add(tmt_proc_tree *tree, pid_t root) {
  size_t n = 0, before = tree->count;
  proc_row *rows = process_table(&n);
  for (bool more = rows != NULL; more;) {
    more = false;
    for (size_t i = 0; i < n; i++) {
      if (rows[i].zombie || rows[i].pid <= 1 || rows[i].pid == getpid() || rows[i].pid == tree->guard ||
          tree_has(tree, &rows[i])) continue;
      bool below = rows[i].pid == root || rows[i].pgid == root || rows[i].ppid == root;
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

/* SIGTERM, once for each of the tree, also for what joined it since the last call */
void tmt_proc_tree_term(tmt_proc_tree *tree, pid_t root) {
  tmt_proc_tree_add(tree, root);
  if (tree->count == 0 && !tree->blind) {
    tree->blind = true; /* no process table: the group at least. The guard ignores it */
    kill(-root, SIGTERM);
  }
  for (size_t i = 0; i < tree->count; i++) {
    if (tree->items[i].told) continue;
    tree->items[i].told = true;
    signal_process(&tree->items[i], SIGTERM);
  }
}

bool tmt_proc_tree_runs(const tmt_proc_tree *tree) {
  proc_row row;
  for (size_t i = 0; i < tree->count; i++) if (still_runs(&tree->items[i], &row)) return true;
  return false;
}

/* Kill the tree, then the group, the guard too. The tree is stopped first, and looked for until all
   of it is: none starts another one unseen */
void tmt_proc_tree_kill(tmt_proc_tree *tree, pid_t root) {
  for (int round = 0; round < 50; round++) {
    bool settled = !tmt_proc_tree_add(tree, root);
    for (size_t i = 0; i < tree->count; i++) {
      proc_row row;
      if (!still_runs(&tree->items[i], &row) || row.stopped) continue;
      signal_process(&tree->items[i], SIGSTOP);
      settled = false;
    }
    if (settled) break;
    poll(NULL, 0, 2);
  }
  for (size_t i = 0; i < tree->count; i++) signal_process(&tree->items[i], SIGKILL);
  kill(-root, SIGKILL);
}

void tmt_proc_tree_free(tmt_proc_tree *tree) {
  free(tree->items);
  memset(tree, 0, sizeof(*tree));
}

/* ---- the guard: one for each command, in its process group ---- */

#define GUARD_GRACE_SEC 3.0

static volatile sig_atomic_t g_stopping;
static void on_stopping(int sig) { (void)sig; g_stopping = 1; }

/* Close every descriptor but keep. No malloc on the usual ways: this runs after a fork of a threaded tmtc */
static void close_others(int keep) {
#ifdef __APPLE__
  struct proc_fdinfo fds[256];
  for (int round = 0; round < 1024; round++) {
    int got = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, (int)sizeof(fds));
    int n = got > 0 ? got / (int)sizeof(fds[0]) : 0, closed = 0;
    for (int i = 0; i < n; i++) if (fds[i].proc_fd != keep && close(fds[i].proc_fd) == 0) closed++;
    if (closed == 0) return;
  }
#else
#ifdef SYS_close_range
  if ((keep == 0 || syscall(SYS_close_range, 0u, (unsigned)keep - 1u, 0u) == 0) &&
      syscall(SYS_close_range, (unsigned)keep + 1u, ~0u, 0u) == 0) return;
#endif
  long max = sysconf(_SC_OPEN_MAX);
  DIR *d = opendir("/proc/self/fd");
  if (d) {
    /* The highest one first known, then all below it */
    for (struct dirent *e; (e = readdir(d)) != NULL;) if (atol(e->d_name) >= max) max = atol(e->d_name) + 1;
    closedir(d);
  }
  for (long fd = 0; fd < (max > 0 ? max : 65536); fd++) if (fd != keep) close((int)fd);
#endif
}

/* The command runs, unless it ended by itself: what it left is the project's then */
static bool command_runs(pid_t command) {
  proc_row row;
  return table_is_ours() ? look_up(command, &row) && !row.zombie : kill(command, 0) == 0;
}

static void guard_main(pid_t tmtc, pid_t command) {
  tmt_proc_tree tree = {0};
  while (getppid() == tmtc) {
    poll(NULL, 0, 100);
    if (g_stopping) tmt_proc_tree_add(&tree, command); /* tmtc may die while it stops the command */
  }
  tmt_proc_tree_add(&tree, command);
  if (!g_stopping && !command_runs(command)) return;
  double start = tmt_now_sec();
  do {
    tmt_proc_tree_term(&tree, command);
    poll(NULL, 0, 20);
  } while ((tmt_proc_tree_runs(&tree) || (tree.blind && command_runs(command))) && tmt_now_sec() - start < GUARD_GRACE_SEC);
  tmt_proc_tree_kill(&tree, command); /* this process too */
}

/* Start the guard of a command that waits for a byte from go before it execs. The guard is in the
   command's group, so the group's number stays its own, and it outlives tmtc for as long as it takes
   to stop the command. Returns its pid, or -1: the command then runs without one */
pid_t tmt_guard_start(pid_t command, int go) {
  pid_t tmtc = getpid(), pid = fork();
  if (pid != 0) return pid;
  static const int ignored[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU };
  for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) signal(ignored[i], SIG_IGN);
  signal(SIGUSR1, on_stopping);
  /* None of tmtc's descriptors: whoever reads its output waits for the last one to close */
  close_others(go);
  if (chdir("/") != 0) { /* it stays where it is */ }
  if (setpgid(0, command) == 0) (void)!write(go, "", 1);
  close(go); /* without the byte, the command does not start */
  guard_main(tmtc, command);
  _exit(0);
}

/* tmtc begins to stop the command: from now on its end is no reason to leave the rest alone */
void tmt_guard_stopping(pid_t guard) { if (guard > 0) kill(guard, SIGUSR1); }

/* The command has ended. The guard is a child of tmtc, so its pid is its own until it is reaped here */
void tmt_guard_end(pid_t guard) {
  if (guard <= 0) return;
  kill(guard, SIGKILL);
  while (waitpid(guard, NULL, 0) < 0 && errno == EINTR) {}
}
