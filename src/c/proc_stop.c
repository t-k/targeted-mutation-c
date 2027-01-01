#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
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
  bool unread; /* only its group is known */
  char mark;   /* while the tree is looked for: where it belongs */
  size_t item; /* and its place in the tree, from 1 */
  size_t outer; /* the first one above it in another group, from 1; n + 1 for none */
} proc_row;

#ifdef TMT_PROC_STOP_MOCK
static int mock_kill(pid_t pid, int sig);
static pid_t mock_getpgid(pid_t pid);
static int mock_waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options);
static int mock_poll(struct pollfd *fds, nfds_t nfds, int timeout);
static double mock_now_sec(void);
static bool mock_look_up(pid_t pid, proc_row *row);
static proc_row *mock_read_table(size_t *count, bool *missed);
static uint64_t mock_start_clock(void);
static uint64_t mock_start_of_now(void);
#define kill mock_kill
#define getpgid mock_getpgid
#define waitid mock_waitid
#define poll mock_poll
#define tmt_now_sec mock_now_sec
#endif

#if defined(__APPLE__) && !defined(TMT_PROC_STOP_MOCK)
static proc_row row_from(const struct kinfo_proc *k) {
  return (proc_row){
    .pid = k->kp_proc.p_pid, .ppid = k->kp_eproc.e_ppid, .pgid = k->kp_eproc.e_pgid,
    .start = (uint64_t)k->kp_proc.p_starttime.tv_sec * 1000000u + (uint64_t)k->kp_proc.p_starttime.tv_usec,
    .zombie = k->kp_proc.p_stat == SZOMB, .stopped = k->kp_proc.p_stat == SSTOP,
  };
}
#endif

/* Why look_up failed: the process has ended, or (the others) it could not be read just now, or never can */
static bool gone(int why) { return why == ENOENT || why == ESRCH; }

static bool look_up(pid_t pid, proc_row *row) {
#ifdef TMT_PROC_STOP_MOCK
  return mock_look_up(pid, row);
#elif defined(__APPLE__)
  int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
  struct kinfo_proc k;
  size_t len = sizeof(k);
  if (sysctl(mib, 4, &k, &len, NULL, 0) != 0) return false;
  if (len < sizeof(k) || k.kp_proc.p_pid != pid) {
    errno = ESRCH;
    return false;
  }
  *row = row_from(&k);
  return true;
#else
  char path[64], buf[1024];
  snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t got = read(fd, buf, sizeof(buf) - 1);
  int why = got < 0 ? errno : ESRCH;
  close(fd);
  errno = why;
  if (got <= 0) return false;
  buf[got] = '\0';
  char *p = strrchr(buf, ')'); /* the name before it may hold anything */
  char state;
  int ppid, pgid;
  unsigned long long start;
  if (!p || sscanf(p + 1, " %c %d %d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu",
                   &state, &ppid, &pgid, &start) != 4) {
    errno = EIO;
    return false;
  }
  *row = (proc_row){ .pid = pid, .ppid = (pid_t)ppid, .pgid = (pid_t)pgid, .start = start,
                     .zombie = state == 'Z' || state == 'X', .stopped = state == 'T' || state == 't' };
  return true;
#endif
}

uint64_t tmt_proc_start(pid_t pid) {
  proc_row row;
  return look_up(pid, &row) ? row.start : 0;
}

#if !defined(__APPLE__) && !defined(TMT_PROC_STOP_MOCK)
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
#ifdef TMT_PROC_STOP_MOCK
  return mock_read_table(count, missed);
#elif defined(__APPLE__)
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
    if (!look_up((pid_t)atol(e->d_name), &row)) {
      if (no_descriptor(errno) || errno == ENOMEM) break;
      if (gone(errno)) {
        *missed = true;
        continue;
      }
      /* It cannot be read just now, or never (another user's, where /proc hides those) */
      row = (proc_row){ .pid = (pid_t)atol(e->d_name), .unread = true };
      row.pgid = getpgid(row.pid);
      if (row.pgid < 0) continue;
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

/* Now in the unit of proc_row.start */
static uint64_t start_clock(void) {
#ifdef TMT_PROC_STOP_MOCK
  return mock_start_clock();
#elif defined(__APPLE__)
  struct timeval now;
  gettimeofday(&now, NULL);
  return (uint64_t)now.tv_sec * 1000000u + (uint64_t)now.tv_usec;
#else
  uint64_t hz = (uint64_t)sysconf(_SC_CLK_TCK);
  struct timespec now;
  clock_gettime(CLOCK_BOOTTIME, &now);
  return (uint64_t)now.tv_sec * hz + (uint64_t)now.tv_nsec / (1000000000u / hz);
#endif
}

/* A copy of the table as it was read after the call, by pid. Commands that run in parallel often stop
   together: those that wait here share the next reading. missed: a process ended while the table was
   read, and may have started one that is not in it. since: when the reading began */
static proc_row *process_table(size_t *count, bool *missed, uint64_t *since) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static proc_row *last;
  static size_t last_count;
  static bool last_missed;
  static uint64_t last_since;
  static double last_began = -1.0;
  double asked = tmt_now_sec();
  pthread_mutex_lock(&mu);
  if (last_began <= asked) {
    free(last);
    last_began = tmt_now_sec();
    last_since = start_clock();
    last = read_table(&last_count, &last_missed);
    if (last) qsort(last, last_count, sizeof(*last), by_pid);
  }
  proc_row *rows = last ? (proc_row *)malloc((last_count + 1) * sizeof(*rows)) : NULL;
  if (rows) memcpy(rows, last, last_count * sizeof(*rows));
  *count = rows ? last_count : 0;
  *missed = last_missed;
  *since = last_since;
  pthread_mutex_unlock(&mu);
  return rows;
}

static proc_row *row_of(proc_row *rows, size_t n, pid_t pid) {
  proc_row key = { .pid = pid };
  return (proc_row *)bsearch(&key, rows, n, sizeof(*rows), by_pid);
}

/* Whether p still runs: its pid may name another process by now. When it cannot be looked at just now,
   any process of that pid that can be signalled counts */
static bool still_runs(const tmt_proc_id *p, proc_row *row) {
  if (look_up(p->pid, row)) return !row->zombie && row->start == p->start;
  if (gone(errno)) return false;
  memset(row, 0, sizeof(*row));
  return kill(p->pid, 0) == 0;
}

/* Signal that very process. Linux: a pidfd keeps naming it between the look and the signal. macOS has
   no such thing: the look comes right before the signal. NOT_NOW: it could not be sent */
typedef enum { NOT_NOW, SENT, ENDED } sent;
static sent signal_process(const tmt_proc_id *p, int sig, pid_t root) {
  proc_row row;
#if !defined(__APPLE__) && !defined(TMT_PROC_STOP_MOCK) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
  int fd = (int)syscall(SYS_pidfd_open, p->pid, 0);
  if (fd < 0 && errno == ESRCH) return ENDED;
  if (fd >= 0) {
    bool found = look_up(p->pid, &row);
    sent did = (found ? row.zombie || row.start != p->start : gone(errno)) ? ENDED : NOT_NOW;
    if (did == NOT_NOW && found) {
      did = syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0) == 0 ? SENT : errno == ESRCH ? ENDED : NOT_NOW;
    }
    close(fd);
    if (did != NOT_NOW) return did;
  }
  /* An old kernel, a container's filter, or no descriptor */
#endif
  if (look_up(p->pid, &row)) {
    if (row.zombie || row.start != p->start) return ENDED;
    return kill(p->pid, sig) == 0 ? SENT : errno == ESRCH ? ENDED : NOT_NOW;
  }
  if (gone(errno)) return ENDED;
  /* It cannot be looked at: whatever is in the command's group is the command's, whoever has the pid */
  if (getpgid(p->pid) != root) return NOT_NOW;
  return kill(p->pid, sig) == 0 ? SENT : errno == ESRCH ? ENDED : NOT_NOW;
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
    if (at->zombie || at->pid <= 1 || at->pid == getpid() || (at->unread && at->pgid != root)) {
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

/* The table is not read in one moment: a parent may have ended after its row was read, and its number gone
   to a stranger that started one before that one's row was read. Nothing that had started when the
   reading began can be such a one: it was the first parent's. The others are looked at once more */
static bool child_of_strangers(proc_row *rows, size_t n, const proc_row *row, pid_t root, uint64_t since) {
  for (size_t steps = 0; row && steps <= n; steps++) {
    if (row->item > 0 || row->pid == root || row->pgid == root || row->ppid == root) return false;
    proc_row now;
    const proc_row *up = row_of(rows, n, row->ppid);
    if (up && row->start >= since && look_up(up->pid, &now) && now.start != up->start) return true;
    /* (When that parent has ended by now, it is taken to be the first one: numbers are handed out in turn, and
       would have to come around, by tens of thousands of processes, while the table was read once) */
    row = up;
  }
  return false;
}

/* Whatever was wrong with the search above: what ran before the command did is not of its making, and gets
   no signal. The clock may have been set back since the command started (macOS): so for one that looks older
   the parents are climbed in the same table, up to one that is the command's for certain. (Not looked up
   anew: one that left the group since the table was read would be lost) */
static bool not_ours(const tmt_proc_tree *tree, proc_row *rows, size_t n, const proc_row *row, pid_t root) {
  if (row->pid <= 1 || row->pid == getpid()) return true;
  if (row->start >= tree->not_before) return false;
  const proc_row *at = row;
  for (int depth = 0; depth < 256 && at && at->pid > 1 && at->pid != getpid(); depth++) {
    if (at->item > 0 || at->pid == root || at->ppid == root || at->pgid == root) return false;
    at = row_of(rows, n, at->ppid);
  }
  return true;
}

/* Add the process root, its group, what runs below it, and below those already in the tree. The
   number must be the command's still: it is while the command is not reaped. All that is new, or
   nothing: blind then. True when any was new */
static bool tree_add(tmt_proc_tree *tree, pid_t root) {
  size_t n = 0, before = tree->count;
  uint64_t since = 0;
  proc_row *rows = process_table(&n, &tree->missed, &since);
  tree->blind = rows == NULL;
  for (size_t i = 0; i < n; i++) {
    /* One of the command's that cannot be looked at: the rest is found, and the group told as one */
    if (rows[i].unread && rows[i].pgid == root) tree->blind = true;
  }
  if (!tree->blind) tree->blind_since = 0;
  else if (tree->blind_since <= 0) tree->blind_since = tmt_now_sec();
  if (!rows) return false;
  for (size_t k = 0; k < tree->count; k++) {
    proc_row *row = row_of(rows, n, tree->items[k].pid);
    tree->items[k].there = row && !row->zombie && (row->unread || row->start == tree->items[k].start);
    if (!tree->items[k].there) continue;
    row->item = k + 1;
    row->mark = INSIDE;
  }
  for (size_t i = 0; i < n; i++) {
    if (!belongs(rows, n, &rows[i], root) || rows[i].item > 0 || rows[i].unread) continue;
    if (not_ours(tree, rows, n, &rows[i], root)) continue;
    if (child_of_strangers(rows, n, &rows[i], root, since)) {
      tree->missed = true; /* what the first parent started is for the next look */
      continue;
    }
    if (tree->count == tree->cap) {
      size_t ncap = tree->cap ? tree->cap * 2 : 16;
      tmt_proc_id *grown = (tmt_proc_id *)realloc(tree->items, ncap * sizeof(*grown));
      if (!grown) {
        tree->blind = true;
        tree->count = before;
        if (tree->blind_since <= 0) tree->blind_since = tmt_now_sec();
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
#ifdef TMT_PROC_STOP_MOCK
  return mock_start_of_now();
#elif defined(__APPLE__)
  return start_clock();
#else
  uint64_t first = start_clock(), now;
  while ((now = start_clock()) == first) {} /* to the beginning of a tick */
  return now;
#endif
}

/* SIGTERM, once for each of the tree that is not another one's to stop. While some cannot be looked at,
   the group gets it as one: at once when that is known at the first signal, otherwise after a moment, in
   which the table may be read again. Nobody knows then who got it: what is found later and had started
   before is taken to have, the others get their own. One that had its own before, or that started in the
   very moment of the signal, may so get a second one: better than none for the rest. The grace is counted
   from the first one sent */
static void tree_term(tmt_proc_tree *tree, pid_t root, double grace) {
  bool some_known = tree->count > 0 && !tree->signalled;
  bool sent_any = false;
  if (tree->blind && tree->group_told == 0 &&
      (some_known || tmt_now_sec() - tree->blind_since >= (grace < .4 ? grace / 4 : .1))) {
    tree->group_told = start_of_now();
    sent_any = kill(-root, SIGTERM) == 0;
  }
  for (size_t i = 0; i < tree->count; i++) {
    tmt_proc_id *p = &tree->items[i];
    if (p->told || p->left_to_other) continue;
    p->told = p->in_group && p->start < tree->group_told;
    if (p->told) continue;
    sent did = signal_process(p, SIGTERM, root);
    p->told = did != NOT_NOW;
    sent_any = sent_any || did == SENT;
  }
  if (sent_any && !tree->signalled) {
    tree->signalled = true;
    tree->begun_at = tmt_now_sec();
  }
}

/* Without a process table nobody knows: the whole grace has to pass then */
static bool tree_runs(const tmt_proc_tree *tree) {
  if (tree->blind) return true;
  proc_row row;
  for (size_t i = 0; i < tree->count; i++) if (still_runs(&tree->items[i], &row)) return true;
  return false;
}

/* Kill the tree and the group. It is stopped first: over is a look that began when all that was known had
   stopped already, and that found no other one. None of them starts another one unseen then */
static void tree_kill(tmt_proc_tree *tree, pid_t root) {
  for (int round = 0; round < 50; round++) {
    bool all_stopped = true;
    for (size_t i = 0; i < tree->count; i++) {
      proc_row row;
      if (!still_runs(&tree->items[i], &row) || row.stopped) continue;
      (void)signal_process(&tree->items[i], SIGSTOP, root);
      all_stopped = false;
    }
    if (!all_stopped) poll(NULL, 0, 2);
    if (!tree_add(tree, root) && all_stopped && !tree->missed) break;
  }
  kill(-root, SIGKILL);
  /* Those in other groups by now, wherever they were at the last look */
  for (size_t i = 0; i < tree->count; i++) (void)signal_process(&tree->items[i], SIGKILL, root);
}

/* One step of stopping a command, a child that is not reaped, to be repeated every few milliseconds
   until it is over: then the group is killed as well. Without ended_too, one that has ended by itself
   before the first step is left alone, with what it left running */
tmt_stop tmt_stop_step(tmt_proc_tree *tree, pid_t command, double grace, bool ended_too) {
  tree_add(tree, command);
  if (!tree->begun) {
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    if (!ended_too) {
      int asked = waitid(P_PID, (id_t)command, &si, WEXITED | WNOHANG | WNOWAIT);
      /* ECHILD: it is reaped already, and its number may be another one's. Any other error (a container's
         filter) tells nothing about it: it is stopped */
      if (asked == 0 ? si.si_pid == command : errno == ECHILD) return TMT_STOP_LEFT;
    }
    /* Signal the group even when the process table looks complete. A shell can fork
       between the snapshot and the first signal. Keep tracking separate groups too. */
    tree->group_told = start_of_now();
    tree->signalled = kill(-command, SIGTERM) == 0;
    if (!tree->signalled) tree->group_told = 0;
    else for (size_t i = 0; i < tree->count; i++) {
      if (tree->items[i].in_group) tree->items[i].told = true;
    }
    tree->begun = true;
    tree->begun_at = tmt_now_sec();
    tree_term(tree, command, grace);
    return TMT_STOP_GOING;
  }
  /* The last ones may have started another one after the look, and ended: what they started is there
     now, or one of those that had ended before its row was read started it, and one more look is due */
  bool runs = tree_runs(tree) || tree_add(tree, command) || tree_runs(tree);
  if (runs || tree->missed) {
    tree_term(tree, command, grace); /* also what it starts while it ends. It may begin the grace */
    if (tmt_now_sec() - tree->begun_at < grace) return TMT_STOP_GOING;
  }
  tree_kill(tree, command);
  return runs ? TMT_STOP_FORCED : TMT_STOP_DONE;
}

void tmt_proc_tree_free(tmt_proc_tree *tree) {
  free(tree->items);
  memset(tree, 0, sizeof(*tree));
}
