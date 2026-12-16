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
#include <limits.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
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
#endif
}

#ifndef __APPLE__
static bool no_descriptor(int why) { return why == EMFILE || why == ENFILE; }
#endif

/* Every process, NULL when the table cannot be read as a whole: part of one would hide some */
static proc_row *read_table(size_t *count) {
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

static proc_row *process_table(size_t *count) {
  proc_row *rows = read_table(count);
  if (rows) qsort(rows, *count, sizeof(*rows), by_pid);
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
  if (!no_descriptor(why)) {
    if (why != ENOSYS && why != EPERM && why != EACCES) return true; /* the others: a container's filter */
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

/* A process in another group than the command's was put there by one above it, which may stop it
   itself when it is told to (a nested tmtc does): it must not get SIGTERM from both. Who that is stays
   known when it ends. The process is this one's to stop once that one is gone, and whoever would
   stop that one, and so on */
static void find_who_stops_it(tmt_proc_tree *tree, tmt_proc_id *p, pid_t root, proc_row *rows, size_t n) {
  const proc_row *self = row_of(rows, n, p->pid), *up = self;
  p->left_to_other = false;
  if (!self || self->start != p->start) return;
  p->in_group = self->pgid == root;
  if (p->in_group) return;
  for (size_t depth = 0; depth < n; depth++) {
    up = row_of(rows, n, up->ppid);
    if (!up || up->zombie || up->item == 0) break;
    if (up->pgid == self->pgid) continue;
    p->by = up->pid;
    p->by_start = up->start;
    break;
  }
  const tmt_proc_id *q = p;
  for (size_t depth = 0; q && q->by > 0 && depth <= tree->count; depth++) {
    const proc_row *by = row_of(rows, n, q->by);
    if (by && by->start == q->by_start && !by->zombie) {
      p->left_to_other = true;
      return;
    }
    const tmt_proc_id *next = NULL;
    for (size_t i = 0; i < tree->count && !next; i++) {
      if (tree->items[i].pid == q->by && tree->items[i].start == q->by_start) next = &tree->items[i];
    }
    q = next;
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
   number must be the command's still: it is while the command is not reaped, or its guard is in the
   group (no process gets the number of a group that exists). True when any was new */
static bool tree_add(tmt_proc_tree *tree, pid_t root) {
  size_t n = 0, before = tree->count;
  proc_row *rows = process_table(&n);
  tree->blind = rows == NULL;
  if (!rows) return false;
  for (size_t k = 0; k < tree->count; k++) {
    proc_row *row = row_of(rows, n, tree->items[k].pid);
    if (!row || row->start != tree->items[k].start || row->zombie) continue;
    row->item = k + 1;
    row->mark = INSIDE;
  }
  for (size_t i = 0; i < n; i++) {
    if (!belongs(rows, n, &rows[i], root) || rows[i].item > 0) continue;
    if (tree->count == tree->cap) {
      size_t ncap = tree->cap ? tree->cap * 2 : 16;
      tmt_proc_id *grown = (tmt_proc_id *)realloc(tree->items, ncap * sizeof(*grown));
      if (!grown) {
        tree->blind = true; /* not all are known */
        break;
      }
      tree->items = grown;
      tree->cap = ncap;
    }
    tree->items[tree->count++] = (tmt_proc_id){ .pid = rows[i].pid, .start = rows[i].start };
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

/* SIGTERM, once for each of the tree that is not another one's to stop */
static void tree_term(tmt_proc_tree *tree, pid_t root) {
  if (tree->blind && tree->count == 0 && tree->group_told == 0) {
    tree->group_told = start_of_now(); /* no process table: the group at least. The guard ignores it */
    kill(-root, SIGTERM);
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

/* Kill the tree. It is stopped first, and looked for until all of it is: none starts another one unseen */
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
  for (size_t i = 0; i < tree->count; i++) (void)signal_process(&tree->items[i], SIGKILL, root);
}

/* The command has not ended by itself: what it left is the project's then */
static bool command_runs(pid_t command) {
  siginfo_t si;
  memset(&si, 0, sizeof(si));
  if (waitid(P_PID, (id_t)command, &si, WEXITED | WNOHANG | WNOWAIT) == 0) return si.si_pid != command;
  proc_row row; /* not a child of this one: the guard asks */
  return table_is_ours() ? look_up(command, &row) && !row.zombie : kill(command, 0) == 0;
}

/* One step of stopping a command, to be repeated every few milliseconds until it is over. One process
   takes all of them. When it is over, what is left to the caller is SIGKILL to the group */
tmt_stop tmt_stop_step(tmt_proc_tree *tree, pid_t command, double grace, bool ended_too) {
  tree_add(tree, command);
  if (!tree->begun) {
    if (!ended_too && !command_runs(command)) return TMT_STOP_LEFT;
    tree->begun = true;
    tree->begun_at = tmt_now_sec();
    tree_term(tree, command);
    return TMT_STOP_GOING;
  }
  bool runs = tree_runs(tree);
  if (runs && tmt_now_sec() - tree->begun_at < grace) {
    tree_term(tree, command); /* also what it starts while it ends */
    return TMT_STOP_GOING;
  }
  tree_kill(tree, command);
  return runs ? TMT_STOP_FORCED : TMT_STOP_DONE;
}

void tmt_proc_tree_free(tmt_proc_tree *tree) {
  free(tree->items);
  memset(tree, 0, sizeof(*tree));
}

/* ---- the guard: one for each command, in its process group ----

   With a guard, it alone stops the command, whether tmtc asks for it or is gone: nothing has to be
   handed over when tmtc dies in the middle of it. They talk over a socket, a byte at a time.
   To the guard: g start the command, s stop it unless it has ended by itself, S stop it and what it left.
   From it: r it is in the group, l the command had ended by itself, d stopped, k stopped by force. */

/* Close every descriptor but a and b. No malloc on the usual ways: this runs after a fork of a threaded tmtc */
static void close_others(int a, int b) {
#ifdef __APPLE__
  struct proc_fdinfo fds[256];
  for (int round = 0; round < 1024; round++) {
    int got = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, (int)sizeof(fds));
    int n = got > 0 ? got / (int)sizeof(fds[0]) : 0, closed = 0;
    for (int i = 0; i < n; i++) {
      if (fds[i].proc_fd != a && fds[i].proc_fd != b && close(fds[i].proc_fd) == 0) closed++;
    }
    if (closed == 0) return;
  }
#else
  unsigned low = (unsigned)(a < b ? a : b), high = (unsigned)(a < b ? b : a);
#ifdef SYS_close_range
  if ((low == 0 || syscall(SYS_close_range, 0u, low - 1u, 0u) == 0) &&
      (high == low + 1 || syscall(SYS_close_range, low + 1u, high - 1u, 0u) == 0) &&
      syscall(SYS_close_range, high + 1u, ~0u, 0u) == 0) return;
#endif
  DIR *d = opendir("/proc/self/fd");
  for (int round = 0, closed = 1; d && closed > 0 && round < 1024; round++) {
    closed = 0;
    rewinddir(d);
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
      int fd = atoi(e->d_name);
      if (isdigit((unsigned char)e->d_name[0]) && fd != a && fd != b && fd != dirfd(d) && close(fd) == 0) closed++;
    }
  }
  if (d) {
    closedir(d);
    return;
  }
  long max = sysconf(_SC_OPEN_MAX);
  for (long fd = 0; fd < (max > 0 ? max : 65536); fd++) {
    if (fd != (long)low && fd != (long)high) close((int)fd);
  }
#endif
}

static void say(int to, char what) {
  (void)!send(to, &what, 1, MSG_NOSIGNAL);
}

static void guard_main(pid_t tmtc, pid_t command, int go, int ctl, double grace) {
  tmt_proc_tree tree = {0};
  say(ctl, 'r');
  for (;;) {
    struct pollfd pfd = { .fd = ctl, .events = POLLIN };
    char asked = 0;
    ssize_t got = poll(&pfd, 1, 100) > 0 ? read(ctl, &asked, 1) : 1;
    /* Gone before it told of the command's end: whatever is left of the command is stopped. The end
       of the socket may come late, another child before its exec can hold it too */
    if (got == 0 || (asked == 0 && getppid() != tmtc)) asked = 'S';
    if (asked == 'g') {
      (void)!write(go, "", 1);
      close(go);
    }
    if (asked != 's' && asked != 'S') continue;
    tmt_stop stop;
    while ((stop = tmt_stop_step(&tree, command, grace, asked == 'S')) == TMT_STOP_GOING) poll(NULL, 0, 20);
    if (stop == TMT_STOP_LEFT) {
      say(ctl, 'l');
      continue;
    }
    say(ctl, stop == TMT_STOP_FORCED ? 'k' : 'd');
    kill(-command, SIGKILL); /* this process too */
  }
}

#ifndef __APPLE__
static bool read_text(const char *path, char *buf, size_t cap) {
  size_t len = 0;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  for (ssize_t n; len < cap - 1 && (n = read(fd, buf + len, cap - 1 - len)) > 0;) len += (size_t)n;
  close(fd);
  buf[len] = '\0';
  return len < cap - 1;
}

/* Whether list, separated by commas, has name */
static bool listed(const char *list, size_t len, const char *name) {
  size_t want = strlen(name);
  for (size_t at = 0; at < len;) {
    size_t n = 0;
    while (at + n < len && list[at + n] != ',') n++;
    if (n == want && strncmp(list + at, name, n) == 0) return true;
    at += n + 1;
  }
  return false;
}

/* The directory the cgroup at path is seen in, and how much of it is the mount point, 0 when it is
   not mounted here as a whole: there may be limits above it then */
static size_t cgroup_dir(const char *path, bool v1, char out[4400]) {
  static char mounts[262144];
  if (!read_text("/proc/self/mountinfo", mounts, sizeof(mounts))) return 0;
  for (char *line = mounts, *nl; *line; line = nl + 1) {
    char root[1024], point[1024], type[64], options[1024];
    nl = strchr(line, '\n');
    if (!nl) break;
    *nl = '\0';
    const char *rest = strstr(line, " - ");
    if (!rest || sscanf(line, "%*s %*s %*s %1023s %1023s", root, point) != 2 ||
        sscanf(rest + 3, "%63s %*s %1023s", type, options) != 2) continue;
    if (strcmp(type, v1 ? "cgroup" : "cgroup2") != 0 || (v1 && !listed(options, strlen(options), "pids"))) continue;
    if (strcmp(root, "/") != 0 || strchr(point, '\\') || strncmp(path, "/..", 3) == 0) continue;
    snprintf(out, 4400, "%s%s", point, strcmp(path, "/") == 0 ? "" : path);
    return strlen(point);
  }
  return 0;
}

/* The limits of the cgroup and of each above it. False as well when they cannot all be seen, as in most containers */
static bool cgroup_room(long spare) {
  char groups[16384], dir[4400], file[4500], text[64];
  if (!read_text("/proc/self/cgroup", groups, sizeof(groups))) return false;
  const char *path = NULL;
  bool v1 = false;
  for (char *line = groups, *nl; *line && !v1; line = nl + 1) { /* number:controllers:path */
    nl = strchr(line, '\n');
    if (!nl) break;
    *nl = '\0';
    char *names = strchr(line, ':'), *at = names ? strchr(names + 1, ':') : NULL;
    if (!at) return false;
    v1 = listed(names + 1, (size_t)(at - names - 1), "pids");
    if (v1 || strncmp(line, "0::", 3) == 0) path = at + 1;
  }
  if (!path) return true; /* a system without this limit */
  size_t top = cgroup_dir(path, v1, dir);
  if (top == 0) return false;
  for (;;) {
    long most = 0, have = 0;
    snprintf(file, sizeof(file), "%s/pids.max", dir);
    bool limits = read_text(file, text, sizeof(text));
    if (limits && strncmp(text, "max", 3) != 0) {
      most = atol(text);
      snprintf(file, sizeof(file), "%s/pids.current", dir);
      if (!read_text(file, text, sizeof(text))) return false;
      have = atol(text);
      if (have + spare > most) return false;
    }
    if (strlen(dir) <= top) {
      /* The uppermost one has neither file, unless there are more above that are not shown here */
      snprintf(file, sizeof(file), "%s/cgroup.events", dir);
      return !limits && access(file, F_OK) != 0;
    }
    *strrchr(dir, '/') = '\0';
  }
}

/* RLIMIT_NPROC counts the threads of the user. Those of all users are cheaper to ask for */
static bool user_room(long spare) {
  struct rlimit lim;
  char buf[4096], path[300];
  long all = 0, threads = 0;
  if (geteuid() == 0 || getrlimit(RLIMIT_NPROC, &lim) != 0 || lim.rlim_cur == RLIM_INFINITY) return true;
  if (read_text("/proc/loadavg", buf, sizeof(buf)) && sscanf(buf, "%*s %*s %*s %*d/%ld", &all) == 1 &&
      (rlim_t)(all + spare) <= lim.rlim_cur) return true;
  DIR *d = opendir("/proc");
  if (!d) return false;
  for (struct dirent *e; (e = readdir(d)) != NULL;) {
    struct stat st;
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    snprintf(path, sizeof(path), "/proc/%s", e->d_name);
    if (stat(path, &st) != 0 || st.st_uid != getuid()) continue;
    snprintf(path, sizeof(path), "/proc/%s/status", e->d_name);
    const char *t = read_text(path, buf, sizeof(buf)) ? strstr(buf, "\nThreads:") : NULL;
    threads += t ? atol(t + 9) : 1;
  }
  closedir(d);
  return (rlim_t)(threads + spare) <= lim.rlim_cur;
}
#endif

/* Whether the limits on processes are known to leave enough that a guard takes none a command needs.
   Asked by one thread at a time, before each launch: the earlier ones count */
bool tmt_guard_room(void) {
  enum { SPARE = 64 };
#ifdef __APPLE__
  int most = 0, mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_RUID, (int)getuid() };
  size_t len = sizeof(most);
  struct rlimit lim;
  if (sysctlbyname("kern.maxprocperuid", &most, &len, NULL, 0) != 0) return false;
  if (getrlimit(RLIMIT_NPROC, &lim) == 0 && lim.rlim_cur < (rlim_t)most) most = (int)lim.rlim_cur;
  len = 0; /* the size is an upper estimate */
  return sysctl(mib, 4, NULL, &len, NULL, 0) == 0 && (long)(len / sizeof(struct kinfo_proc)) + SPARE <= (long)most;
#else
  return cgroup_room(SPARE) && user_room(SPARE);
#endif
}

/* Start the guard of a command that waits for a byte from go before it execs. The guard is in the
   command's group, so the group's number stays its own, and it outlives tmtc for as long as it takes
   to stop the command. Returns its pid, or -1: the command then runs without one */
pid_t tmt_guard_start(pid_t command, int go, int ctl, double grace) {
  pid_t tmtc = getpid(), pid = fork();
  if (pid != 0) return pid;
  static const int ignored[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU };
  for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) signal(ignored[i], SIG_IGN);
  /* None of tmtc's descriptors: whoever reads its output waits for the last one to close */
  close_others(go, ctl);
  if (chdir("/") != 0) { /* it stays where it is */ }
  if (setpgid(0, command) != 0) _exit(0); /* without the byte, the command does not start */
  guard_main(tmtc, command, go, ctl, grace);
  _exit(0);
}

void tmt_guard_tell(int ctl, char what) { say(ctl, what); }

/* What the guard has said, 0 for nothing yet, -1 when something killed it */
int tmt_guard_said(int ctl) {
  char what;
  ssize_t got = recv(ctl, &what, 1, MSG_DONTWAIT);
  if (got == 1) return what;
  return got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
}

/* The command has ended. The guard is a child of tmtc, so its pid is its own until it is reaped here */
void tmt_guard_end(pid_t guard) {
  if (guard <= 0) return;
  kill(guard, SIGKILL);
  while (waitpid(guard, NULL, 0) < 0 && errno == EINTR) {}
}
