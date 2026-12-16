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
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    errno = 0;
    if (!look_up((pid_t)atol(e->d_name), &row)) {
      if (!no_descriptor(errno)) continue;
      free(rows); /* half a table would hide some */
      closedir(d);
      *count = 0;
      return NULL;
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
  return rows;
#endif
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
#ifndef __APPLE__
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
  if (no_descriptor(why)) {
    /* Without one: whatever is in the command's group is the command's, whoever has the pid */
    if (getpgid(p->pid) != root) return false;
    return kill(p->pid, sig) == 0 || errno == ESRCH;
  }
  if (why != ENOSYS && why != EPERM && why != EACCES) return true; /* the others: a container's filter */
  errno = 0;
  if (!look_up(p->pid, &row)) return !no_descriptor(errno);
  if (row.zombie || row.start != p->start) return true;
#else
  (void)root;
  if (!still_runs(p, &row)) return true;
#endif
  return kill(p->pid, sig) == 0 || errno == ESRCH;
}

static bool tree_has(const tmt_proc_tree *tree, const proc_row *row) {
  for (size_t k = 0; k < tree->count; k++) {
    if (tree->items[k].pid == row->pid && tree->items[k].start == row->start) return true;
  }
  return false;
}

static const proc_row *row_of(const proc_row *rows, size_t n, pid_t pid) {
  for (size_t i = 0; i < n; i++) if (rows[i].pid == pid) return &rows[i];
  return NULL;
}

/* A process in another group than the command's was put there by one above it, which may stop it
   itself when it is told to (a nested tmtc does): it must not get SIGTERM from both. Who that is stays
   known when it ends. The process is this one's to stop once that one is gone, and whoever would
   stop that one, and so on */
static void find_who_stops_it(tmt_proc_tree *tree, tmt_proc_id *p, pid_t root, const proc_row *rows, size_t n) {
  const proc_row *self = row_of(rows, n, p->pid), *up = self;
  p->left_to_other = false;
  if (!self || self->start != p->start) return;
  p->in_group = self->pgid == root;
  if (p->in_group) return;
  for (size_t depth = 0; depth < n; depth++) {
    up = row_of(rows, n, up->ppid);
    if (!up || up->zombie || !tree_has(tree, up)) break;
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
  if (rows) tree->blind = false;
  for (size_t i = 0; rows && i < tree->count; i++) find_who_stops_it(tree, &tree->items[i], root, rows, n);
  free(rows);
  return tree->count > before;
}

/* A socket, for writing to it without SIGPIPE when something killed the guard. The guard reads at
   once, so a full one is tried again for a moment */
static bool tell_guard(const tmt_proc_tree *tree, const tmt_proc_id *p) {
  if (tree->guard <= 0) return true;
  for (int tries = 0; tries < 50; tries++) {
    if (send(tree->note, p, sizeof(*p), MSG_NOSIGNAL) == (ssize_t)sizeof(*p)) return true;
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOBUFS && errno != EINTR) return false;
    poll(NULL, 0, 1);
  }
  return false;
}

/* Before any signal: should tmtc die while it stops the tree, the guard goes on from there, also when
   the parents of these are gone by then and nobody could find them any more */
void tmt_proc_tree_hand(tmt_proc_tree *tree) {
  for (size_t i = 0; i < tree->count; i++) {
    tmt_proc_id *p = &tree->items[i], note = *p;
    note.told = p->told || !p->left_to_other;
    if (p->shared && p->shared_told == note.told) continue;
    if (!tell_guard(tree, &note)) return;
    p->shared = true;
    p->shared_told = note.told;
  }
}

/* SIGTERM, once for each of the tree that is not another one's to stop. It does not look for more: the
   caller may have checked since that the command still runs */
void tmt_proc_tree_term(tmt_proc_tree *tree, pid_t root) {
  if (tree->count == 0) tree->blind = true; /* no process table: the group at least. The guard ignores it */
  if (!tree->begun) {
    tree->begun = true; /* from now on the command's end is no reason to leave the rest alone */
    (void)tell_guard(tree, &(tmt_proc_id){ .told = tree->blind });
  }
  if (tree->blind && !tree->group_told && tree->count == 0) {
    tree->group_told = true;
    kill(-root, SIGTERM);
  }
  for (size_t i = 0; i < tree->count; i++) {
    tmt_proc_id *p = &tree->items[i];
    if (p->told || p->left_to_other) continue;
    p->told = (p->in_group && tree->group_told) || signal_process(p, SIGTERM, root);
  }
}

/* Without a process table nobody knows: the whole grace has to pass then */
bool tmt_proc_tree_runs(const tmt_proc_tree *tree) {
  if (tree->blind) return true;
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
      (void)signal_process(&tree->items[i], SIGSTOP, root);
      settled = false;
    }
    if (settled) break;
    poll(NULL, 0, 2);
  }
  for (size_t i = 0; i < tree->count; i++) (void)signal_process(&tree->items[i], SIGKILL, root);
  kill(-root, SIGKILL);
}

void tmt_proc_tree_free(tmt_proc_tree *tree) {
  free(tree->items);
  memset(tree, 0, sizeof(*tree));
}

/* ---- the guard: one for each command, in its process group ---- */

#define GUARD_GRACE_SEC 3.0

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
  long max = sysconf(_SC_OPEN_MAX);
  DIR *d = opendir("/proc/self/fd");
  if (d) {
    for (struct dirent *e; (e = readdir(d)) != NULL;) if (atol(e->d_name) >= max) max = atol(e->d_name) + 1;
    closedir(d);
  }
  for (long fd = 0; fd < (max > 0 ? max : 65536); fd++) {
    if (fd != (long)low && fd != (long)high) close((int)fd);
  }
#endif
}

/* The command runs, unless it ended by itself: what it left is the project's then */
static bool command_runs(pid_t command) {
  proc_row row;
  return table_is_ours() ? look_up(command, &row) && !row.zombie : kill(command, 0) == 0;
}

/* Add what tmtc has told of. False at the end of the pipe */
static bool hear(int notes, tmt_proc_tree *tree) {
  tmt_proc_id p;
  ssize_t got;
  while ((got = read(notes, &p, sizeof(p))) == (ssize_t)sizeof(p)) { /* datagrams: whole */
    if (p.pid == 0) { /* the stop has begun. told: without a process table, by a signal to the group */
      tree->begun = true;
      tree->blind = tree->group_told = p.told;
      continue;
    }
    size_t at = 0;
    while (at < tree->count && (tree->items[at].pid != p.pid || tree->items[at].start != p.start)) at++;
    if (at < tree->count) {
      tree->items[at] = p;
      continue;
    }
    if (tree->count == tree->cap) {
      size_t ncap = tree->cap ? tree->cap * 2 : 16;
      tmt_proc_id *grown = (tmt_proc_id *)realloc(tree->items, ncap * sizeof(*grown));
      if (!grown) continue;
      tree->items = grown;
      tree->cap = ncap;
    }
    tree->items[tree->count++] = p;
  }
  return got < 0 && (errno == EAGAIN || errno == EINTR);
}

static void guard_main(pid_t tmtc, pid_t command, int notes) {
  tmt_proc_tree tree = {0};
  struct pollfd pfd = { .fd = notes, .events = POLLIN };
  while (getppid() == tmtc) {
    /* The end of the pipe may come late: another child before its exec can hold it too */
    if (poll(&pfd, 1, 100) > 0 && !hear(notes, &tree)) {
      pfd.fd = -1;
      poll(NULL, 0, 1);
    }
  }
  (void)hear(notes, &tree);
  tmt_proc_tree_add(&tree, command);
  if (!tree.begun && !command_runs(command)) return;
  double start = tmt_now_sec();
  do {
    tmt_proc_tree_term(&tree, command);
    poll(NULL, 0, 20);
    tmt_proc_tree_add(&tree, command);
  } while (tmt_proc_tree_runs(&tree) && tmt_now_sec() - start < GUARD_GRACE_SEC);
  tmt_proc_tree_kill(&tree, command); /* this process too */
}

#ifndef __APPLE__
static long number_in(const char *path) { /* -1: none, or no limit */
  char buf[64];
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
  if (fd >= 0) close(fd);
  if (n <= 0 || !isdigit((unsigned char)buf[0])) return -1;
  buf[n] = '\0';
  return atol(buf);
}
#endif

/* Whether the limits on processes leave enough that a guard takes none a command needs. Asked by one
   thread at a time */
bool tmt_guard_room(void) {
  enum { SPARE = 64 };
  static double asked = -1.0;
  static bool room;
  double now = tmt_now_sec();
  if (asked >= 0.0 && now - asked < 0.1) return room;
  asked = now;
  room = true;
#ifdef __APPLE__
  int most = 0, mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_RUID, (int)getuid() };
  size_t len = sizeof(most);
  struct rlimit lim;
  if (sysctlbyname("kern.maxprocperuid", &most, &len, NULL, 0) != 0) most = INT_MAX;
  if (getrlimit(RLIMIT_NPROC, &lim) == 0 && lim.rlim_cur < (rlim_t)most) most = (int)lim.rlim_cur;
  len = 0; /* the size is an upper estimate */
  if (sysctl(mib, 4, NULL, &len, NULL, 0) == 0) room = (long)(len / sizeof(struct kinfo_proc)) + SPARE <= (long)most;
#else
  /* cgroup v2: the limit of this group and of each above it */
  char buf[4096], path[4400];
  int fd = open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
  ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
  if (fd >= 0) close(fd);
  buf[n > 0 ? n : 0] = '\0';
  char *at = strncmp(buf, "0::/", 4) == 0 ? buf : strstr(buf, "\n0::/");
  if (at) {
    char *dir = strchr(at, '/');
    dir[strcspn(dir, "\n")] = '\0';
    for (bool last = false; room && !last;) {
      snprintf(path, sizeof(path), "/sys/fs/cgroup%s/pids.max", dir);
      long most = number_in(path);
      snprintf(path, sizeof(path), "/sys/fs/cgroup%s/pids.current", dir);
      long have = number_in(path);
      if (most >= 0 && have + SPARE > most) room = false;
      char *slash = strrchr(dir, '/');
      last = !slash;
      if (slash) *slash = '\0';
    }
  }
  struct rlimit lim;
  if (room && geteuid() != 0 && getrlimit(RLIMIT_NPROC, &lim) == 0 && lim.rlim_cur < 4096) {
    /* It counts the threads of the user. Larger limits are not worth the look */
    long threads = 0;
    DIR *d = opendir("/proc");
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
      struct stat st;
      if (!isdigit((unsigned char)e->d_name[0])) continue;
      snprintf(path, sizeof(path), "/proc/%s", e->d_name);
      if (stat(path, &st) != 0 || st.st_uid != getuid()) continue;
      snprintf(path, sizeof(path), "/proc/%s/status", e->d_name);
      fd = open(path, O_RDONLY | O_CLOEXEC);
      n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
      if (fd >= 0) close(fd);
      buf[n > 0 ? n : 0] = '\0';
      const char *t = strstr(buf, "\nThreads:");
      threads += t ? atol(t + 9) : 1;
    }
    if (d) closedir(d);
    room = threads + SPARE <= (long)lim.rlim_cur;
  }
#endif
  return room;
}

/* Start the guard of a command that waits for a byte from go before it execs. The guard is in the
   command's group, so the group's number stays its own, and it outlives tmtc for as long as it takes
   to stop the command. notes: what tmtc tells of while it stops it. Returns its pid, or -1: the command then runs without one */
pid_t tmt_guard_start(pid_t command, int go, int notes) {
  pid_t tmtc = getpid(), pid = fork();
  if (pid != 0) return pid;
  static const int ignored[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU };
  for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) signal(ignored[i], SIG_IGN);
  /* None of tmtc's descriptors: whoever reads its output waits for the last one to close */
  close_others(go, notes);
  if (chdir("/") != 0) { /* it stays where it is */ }
  if (setpgid(0, command) != 0) _exit(0); /* without the byte, the command does not start */
  (void)!write(go, "", 1);
  close(go);
  guard_main(tmtc, command, notes);
  _exit(0);
}

/* The command has ended. The guard is a child of tmtc, so its pid is its own until it is reaped here */
void tmt_guard_end(pid_t guard) {
  if (guard <= 0) return;
  kill(guard, SIGKILL);
  while (waitpid(guard, NULL, 0) < 0 && errno == EINTR) {}
}
