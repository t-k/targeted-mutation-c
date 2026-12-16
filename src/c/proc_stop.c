#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif

/* Stopping a command with everything it started, also what moved to a process group of its own (a
   tmtc run by the tests of another one does that for each command). What a command that ended by
   itself left running is the project's own: not touched. A process that leaves its parent behind (a
   daemon) between two looks is not found. */

#include "tmt_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#else
#include <sys/syscall.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* SO_NOSIGPIPE, set where the socket is made */
#endif

typedef struct {
  pid_t pid, ppid, pgid;
  uint64_t start; /* macOS: microseconds since 1970; Linux: clock ticks since boot */
  bool zombie, stopped;
  char mark;   /* while the tree is looked for: where it belongs */
  size_t item; /* and its place in the tree, from 1 */
  size_t outer; /* the first one above it in another group, from 1; n + 1 for none */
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

#ifndef __APPLE__
/* Whether /proc tells of the same processes as kill(): not when it is missing, or another PID namespace's */
static bool table_is_ours(void) {
  char buf[4096];
  int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
  ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
  if (fd >= 0) close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  /* NSpid: the pid in each namespace from the table's down to this process's */
  const char *pid = strstr(buf, "\nPid:"), *ns = strstr(buf, "\nNSpid:");
  long outer = 0, inner = 0;
  if (!pid || sscanf(pid + 5, "%ld", &outer) != 1 || outer != (long)getpid()) return false;
  if (!ns) return false; /* it does not tell: then only the group is stopped */
  char line[64];
  snprintf(line, sizeof(line), "%.*s", (int)strcspn(ns + 1, "\n"), ns + 1);
  return sscanf(line + 6, "%ld %ld", &outer, &inner) == 1;
}

static bool no_descriptor(int why) { return why == EMFILE || why == ENFILE; }
#endif

/* Every process, NULL when the table cannot be read as a whole: part of one would hide some */
static proc_row *read_table(size_t *count, bool *missed) {
  *count = 0;
  *missed = false;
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
  bool whole = false;
  for (;;) {
    proc_row row;
    errno = 0;
    struct dirent *e = readdir(d);
    if (!e) {
      whole = errno == 0;
      break;
    }
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    errno = 0;
    if (!look_up((pid_t)atol(e->d_name), &row)) {
      if (no_descriptor(errno) || errno == ENOMEM) break;
      *missed = true;
      continue;
    }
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
  if (!whole) {
    free(rows);
    *count = 0;
    return NULL;
  }
  return rows;
#endif
}

static int by_pid(const void *a, const void *b) {
  pid_t x = ((const proc_row *)a)->pid, y = ((const proc_row *)b)->pid;
  return x < y ? -1 : x > y;
}

/* A copy of the table as it was read after the call, by pid. Commands that run in parallel often stop
   together: those that wait here share the next reading. missed: a process ended while the table was
   read, and may have started one that is not in it */
static proc_row *process_table(size_t *count, bool *missed) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static proc_row *last;
  static size_t last_count;
  static bool last_missed;
  static double last_began = -1.0;
  double asked = tmt_now_sec();
  pthread_mutex_lock(&mu);
  if (last_began <= asked) {
    free(last);
    last_began = tmt_now_sec();
    last = read_table(&last_count, &last_missed);
    if (last) qsort(last, last_count, sizeof(*last), by_pid);
  }
  proc_row *rows = last ? (proc_row *)malloc((last_count + 1) * sizeof(*rows)) : NULL;
  if (rows) memcpy(rows, last, last_count * sizeof(*rows));
  *count = rows ? last_count : 0;
  *missed = last_missed;
  pthread_mutex_unlock(&mu);
  return rows;
}

static proc_row *row_of(proc_row *rows, size_t n, pid_t pid) {
  proc_row key = { .pid = pid };
  return (proc_row *)bsearch(&key, rows, n, sizeof(*rows), by_pid);
}

/* Whether p still runs: its pid may name another process by now. With no descriptor to look with, any
   process of that pid counts */
static bool still_runs(const tmt_proc_id *p, proc_row *row) {
  errno = 0;
  if (look_up(p->pid, row)) return !row->zombie && row->start == p->start;
#ifndef __APPLE__
  if (no_descriptor(errno)) {
    memset(row, 0, sizeof(*row));
    return kill(p->pid, 0) == 0;
  }
#endif
  return false;
}

/* Signal that very process. Linux: a pidfd keeps naming it between the look and the signal. macOS has
   no such thing: the look comes right before the signal. False when it could not be sent just now */
static bool signal_process(const tmt_proc_id *p, int sig, pid_t root) {
  proc_row row;
#ifdef __APPLE__
  (void)root;
  if (!still_runs(p, &row)) return true;
  return kill(p->pid, sig) == 0 || errno == ESRCH;
#else
  int why = ENOSYS;
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
  int fd = (int)syscall(SYS_pidfd_open, p->pid, 0);
  why = errno;
  if (fd >= 0) {
    errno = 0;
    bool found = look_up(p->pid, &row);
    why = errno;
    if (found || !no_descriptor(why)) {
      bool sent = !found || row.zombie || row.start != p->start || syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0) == 0;
      why = errno;
      close(fd);
      if (sent) return true;
    } else {
      close(fd);
    }
  }
#endif
  if (why == ESRCH) return true;
  if (!no_descriptor(why)) { /* an old kernel, or a container's filter */
    errno = 0;
    bool found = look_up(p->pid, &row);
    if (found || !no_descriptor(errno)) {
      if (!found || row.zombie || row.start != p->start) return true;
      return kill(p->pid, sig) == 0 || errno == ESRCH;
    }
  }
  /* No descriptor to look with: whatever is in the command's group is the command's, whoever has the pid */
  if (getpgid(p->pid) != root) return false;
  return kill(p->pid, sig) == 0 || errno == ESRCH;
#endif
}

/* The row of the first one above row in another group than its own, 0 without one in the tree. Each row
   is climbed over once */
static size_t outer_of(proc_row *rows, size_t n, proc_row *row) {
  size_t found = n + 1, steps = 0;
  proc_row *at = row;
  while (steps++ <= n) {
    if (at->outer > 0) {
      found = at->outer;
      break;
    }
    proc_row *up = row_of(rows, n, at->ppid);
    if (!up || up->zombie || up->item == 0) break;
    if (up->pgid != at->pgid) {
      found = (size_t)(up - rows) + 1;
      break;
    }
    at = up;
  }
  for (proc_row *k = row; k && k->outer == 0; k = k == at ? NULL : row_of(rows, n, k->ppid)) k->outer = found;
  return found <= n ? found : 0;
}

/* A process in another group than the command's was put there by one above it, which may stop it
   itself when it is told to (a nested tmtc does): it must not get SIGTERM from both. Who that is stays
   known when it ends. The process is this one's to stop once that one is gone, and whoever would
   stop that one, and so on. (When something kills that one after it sent SIGTERM and before it was
   done, there is no telling, and the process may get a second one) */
static void find_who_stops_it(tmt_proc_tree *tree, tmt_proc_id *p, pid_t root, proc_row *rows, size_t n) {
  proc_row *self = row_of(rows, n, p->pid);
  p->left_to_other = false;
  if (!self || self->start != p->start) return;
  p->in_group = self->pgid == root;
  if (p->in_group) return;
  size_t outer = outer_of(rows, n, self);
  if (outer > 0) p->by = rows[outer - 1].item;
  for (size_t depth = 0; p->by > 0 && depth <= tree->count; depth++) {
    if (tree->items[p->by - 1].there) {
      p->left_to_other = true;
      return;
    }
    p->by = tree->items[p->by - 1].by; /* gone for good */
  }
}

enum { UNKNOWN, VISITING, INSIDE, OUTSIDE };

/* Whether row belongs to the command: by itself, or through one above it. Each row is climbed over once */
static bool belongs(proc_row *rows, size_t n, proc_row *row, pid_t root) {
  proc_row *at = row;
  char mark = OUTSIDE;
  while (at && at->mark != VISITING) { /* pids used again while the table was read may make a circle */
    if (at->mark != UNKNOWN) {
      mark = at->mark;
      break;
    }
    if (at->zombie || at->pid <= 1 || at->pid == getpid()) {
      at->mark = OUTSIDE;
      break;
    }
    if (at->pid == root || at->pgid == root || at->ppid == root) {
      mark = at->mark = INSIDE;
      break;
    }
    at->mark = VISITING;
    at = row_of(rows, n, at->ppid);
  }
  for (at = row; at && at->mark == VISITING; at = row_of(rows, n, at->ppid)) at->mark = mark;
  return row->mark == INSIDE;
}

/* Add the process root, its group, what runs below it, and below those already in the tree. The
   number must be the command's still: it is while the command is not reaped. All that is new, or
   nothing: blind then. True when any was new */
static bool tree_add(tmt_proc_tree *tree, pid_t root) {
  size_t n = 0, before = tree->count;
  proc_row *rows = process_table(&n, &tree->missed);
  tree->blind = rows == NULL;
  if (!rows) return false;
  tree->seen_at = tmt_now_sec();
  for (size_t k = 0; k < tree->count; k++) {
    proc_row *row = row_of(rows, n, tree->items[k].pid);
    tree->items[k].there = row && row->start == tree->items[k].start && !row->zombie;
    if (!tree->items[k].there) continue;
    row->item = k + 1;
    row->mark = INSIDE;
  }
  for (size_t i = 0; i < n; i++) {
    if (!belongs(rows, n, &rows[i], root) || rows[i].item > 0) continue;
    if (tree->count == tree->cap) {
      size_t ncap = tree->cap ? tree->cap * 2 : 16;
      tmt_proc_id *grown = (tmt_proc_id *)realloc(tree->items, ncap * sizeof(*grown));
      if (!grown) {
        tree->blind = true;
        tree->count = before;
        free(rows);
        return false;
      }
      tree->items = grown;
      tree->cap = ncap;
    }
    tree->items[tree->count++] = (tmt_proc_id){ .pid = rows[i].pid, .start = rows[i].start, .there = true };
    rows[i].item = tree->count;
  }
  for (size_t i = 0; i < tree->count; i++) find_who_stops_it(tree, &tree->items[i], root, rows, n);
  free(rows);
  return tree->count > before;
}

/* A moment in the unit of proc_row.start: what starts from now on has no smaller one, what runs has */
static uint64_t start_of_now(void) {
#ifdef __APPLE__
  struct timeval now;
  gettimeofday(&now, NULL);
  return (uint64_t)now.tv_sec * 1000000u + (uint64_t)now.tv_usec;
#else
  long hz = sysconf(_SC_CLK_TCK);
  uint64_t ticks[2] = {0, 0};
  do { /* to the beginning of a tick */
    struct timespec now;
    clock_gettime(CLOCK_BOOTTIME, &now);
    ticks[1] = (uint64_t)now.tv_sec * (uint64_t)hz + (uint64_t)now.tv_nsec / (1000000000u / (uint64_t)hz);
    if (ticks[0] == 0) ticks[0] = ticks[1];
  } while (ticks[0] == ticks[1]);
  return ticks[1];
#endif
}

/* SIGTERM, once for each of the tree that is not another one's to stop. While there is no process table
   to find more in, the group gets it as one after a moment. Nobody knows then who got it: what is found
   later and had started before is taken to have, the others get their own. One that had its own before,
   or that started in the very moment of the signal, may so get a second one: better than none for the rest */
static void tree_term(tmt_proc_tree *tree, pid_t root, double grace) {
  double now = tmt_now_sec();
  if (tree->blind && tree->group_told == 0 && now - tree->seen_at >= (grace < .4 ? grace / 4 : .1)) {
    tree->group_told = start_of_now();
    kill(-root, SIGTERM);
    if (tree->count == 0) tree->begun_at = now; /* the first signal at all */
  }
  for (size_t i = 0; i < tree->count; i++) {
    tmt_proc_id *p = &tree->items[i];
    if (p->told || p->left_to_other) continue;
    p->told = (p->in_group && p->start < tree->group_told) || signal_process(p, SIGTERM, root);
  }
}

/* Without a process table nobody knows: the whole grace has to pass then */
static bool tree_runs(const tmt_proc_tree *tree) {
  if (tree->blind) return true;
  proc_row row;
  for (size_t i = 0; i < tree->count; i++) if (still_runs(&tree->items[i], &row)) return true;
  return false;
}

/* Kill the tree and the group. It is stopped first, and looked for until all of it is: none starts another one unseen */
static void tree_kill(tmt_proc_tree *tree, pid_t root) {
  for (int round = 0; round < 50; round++) {
    bool settled = !tree_add(tree, root);
    for (size_t i = 0; i < tree->count; i++) {
      proc_row row;
      if (!still_runs(&tree->items[i], &row) || row.stopped) continue;
      (void)signal_process(&tree->items[i], SIGSTOP, root);
      settled = false;
    }
    if (settled) break;
    poll(NULL, 0, 2);
  }
  for (size_t i = 0; i < tree->count; i++) {
    if (tree->blind || !tree->items[i].in_group) (void)signal_process(&tree->items[i], SIGKILL, root);
  }
  kill(-root, SIGKILL);
}

/* One step of stopping a command, a child that is not reaped, to be repeated every few milliseconds
   until it is over: then the group is killed as well. Without ended_too, one that has ended by itself
   before the first step is left alone, with what it left running */
tmt_stop tmt_stop_step(tmt_proc_tree *tree, pid_t command, double grace, bool ended_too) {
  tree_add(tree, command);
  if (!tree->begun) {
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    /* (an error: it is reaped already, and its number may be another one's) */
    if (!ended_too && (waitid(P_PID, (id_t)command, &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid == command)) {
      return TMT_STOP_LEFT;
    }
    tree->begun = true;
    tree->begun_at = tmt_now_sec();
    if (tree->blind) tree->seen_at = tree->begun_at;
    tree_term(tree, command, grace);
    return TMT_STOP_GOING;
  }
  /* The last ones may have started another one after the look, and ended: what they started is there
     now, or one of those that had ended before its row was read started it, and one more look is due */
  bool runs = tree_runs(tree) || tree_add(tree, command) || tree_runs(tree);
  if ((runs || tree->missed) && tmt_now_sec() - tree->begun_at < grace) {
    tree_term(tree, command, grace); /* also what it starts while it ends */
    return TMT_STOP_GOING;
  }
  tree_kill(tree, command);
  return runs ? TMT_STOP_FORCED : TMT_STOP_DONE;
}

void tmt_proc_tree_free(tmt_proc_tree *tree) {
  free(tree->items);
  memset(tree, 0, sizeof(*tree));
}
