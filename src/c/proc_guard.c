#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif

/* Stopping a command with everything it started, also what moved to a process group of its own (a
   tmtc run by the tests of another one does that for each command), and also when tmtc itself is
   killed. What a command that ended by itself left running is the project's own: not touched. */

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
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

typedef struct {
  pid_t pid, ppid;
  uint64_t start;
  bool zombie;
} proc_row;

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
      free(all);
      if (errno == ENOMEM) continue;
      return NULL;
    }
    size_t n = len / sizeof(*all);
    proc_row *rows = (proc_row *)malloc((n + 1) * sizeof(*rows));
    for (size_t i = 0; rows && i < n; i++) {
      rows[i].pid = all[i].kp_proc.p_pid;
      rows[i].ppid = all[i].kp_eproc.e_ppid;
      rows[i].start = (uint64_t)all[i].kp_proc.p_starttime.tv_sec * 1000000u +
                      (uint64_t)all[i].kp_proc.p_starttime.tv_usec;
      rows[i].zombie = all[i].kp_proc.p_stat == SZOMB;
    }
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
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    char path[300], buf[1024];
    snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ssize_t got = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (got <= 0) continue;
    buf[got] = '\0';
    char *p = strrchr(buf, ')'); /* the name before it may hold anything */
    char state;
    int ppid;
    unsigned long long start;
    if (!p || sscanf(p + 1, " %c %d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu",
                     &state, &ppid, &start) != 3) continue;
    if (*count == cap) {
      size_t ncap = cap ? cap * 2 : 256;
      proc_row *grown = (proc_row *)realloc(rows, ncap * sizeof(*grown));
      if (!grown) break;
      rows = grown;
      cap = ncap;
    }
    rows[*count].pid = (pid_t)atoi(e->d_name);
    rows[*count].ppid = (pid_t)ppid;
    rows[*count].start = start;
    rows[(*count)++].zombie = state == 'Z' || state == 'X';
  }
  closedir(d);
  return rows;
#endif
}

static const proc_row *row_of(const proc_row *rows, size_t n, pid_t pid) {
  for (size_t i = 0; i < n; i++) if (rows[i].pid == pid) return &rows[i];
  return NULL;
}

/* Whether p still is the process seen before: a pid may name another one by now */
static bool same_process(const tmt_proc_id *p, const proc_row *rows, size_t n) {
  const proc_row *row = row_of(rows, n, p->pid);
  return row && !row->zombie && row->start == p->start;
}

/* Add the processes below root, and below those already in the tree. True when there were any */
bool tmt_proc_tree_add(tmt_proc_tree *tree, pid_t root) {
  size_t n = 0, before = tree->count;
  proc_row *rows = process_table(&n);
  /* every member's children, then theirs; -1 stands for root */
  for (size_t at = 0; rows && at <= tree->count; at++) {
    pid_t parent = at == 0 ? root : tree->items[at - 1].pid;
    if (at > 0 && !same_process(&tree->items[at - 1], rows, n)) continue;
    for (size_t i = 0; i < n; i++) {
      if (rows[i].ppid != parent || rows[i].zombie || rows[i].pid <= 1 || rows[i].pid == getpid()) continue;
      bool known = false;
      for (size_t k = 0; k < tree->count && !known; k++) {
        known = tree->items[k].pid == rows[i].pid && tree->items[k].start == rows[i].start;
      }
      if (known) continue;
      if (tree->count == tree->cap) {
        size_t ncap = tree->cap ? tree->cap * 2 : 16;
        tmt_proc_id *grown = (tmt_proc_id *)realloc(tree->items, ncap * sizeof(*grown));
        if (!grown) break;
        tree->items = grown;
        tree->cap = ncap;
      }
      tree->items[tree->count++] = (tmt_proc_id){ .pid = rows[i].pid, .start = rows[i].start };
    }
  }
  free(rows);
  return tree->count > before;
}

/* Send sig (0: none) to those still running. Returns how many there are */
size_t tmt_proc_tree_signal(const tmt_proc_tree *tree, int sig) {
  if (tree->count == 0) return 0;
  size_t n = 0, running = 0;
  proc_row *rows = process_table(&n);
  for (size_t i = 0; rows && i < tree->count; i++) {
    if (!same_process(&tree->items[i], rows, n)) continue;
    running++;
    if (sig != 0) kill(tree->items[i].pid, sig);
  }
  free(rows);
  return running;
}

/* Kill the group pgid and the tree. They are stopped first, so that none starts another one, unseen,
   between the look and the kill */
void tmt_proc_tree_kill(tmt_proc_tree *tree, pid_t pgid) {
  kill(-pgid, SIGSTOP);
  for (int round = 0; round < 16; round++) {
    (void)tmt_proc_tree_signal(tree, SIGSTOP);
    if (!tmt_proc_tree_add(tree, pgid)) break;
  }
  (void)tmt_proc_tree_signal(tree, SIGKILL);
  kill(-pgid, SIGKILL);
}

void tmt_proc_tree_free(tmt_proc_tree *tree) {
  free(tree->items);
  memset(tree, 0, sizeof(*tree));
}

/* ---- the guard: a process that outlives tmtc for as long as it takes to stop its commands ---- */

static int g_guard_fd = -1;

typedef struct {
  pid_t pgid;
  int running; /* 1: started, 0: ended */
} guard_note;

#define GUARD_GRACE_SEC 3.0

static void guard_stop(const pid_t *groups, size_t n) {
  tmt_proc_tree *trees = (tmt_proc_tree *)calloc(n ? n : 1, sizeof(*trees));
  bool *gone = (bool *)calloc(n ? n : 1, sizeof(*gone));
  if (!trees || !gone) return;
  for (size_t i = 0; i < n; i++) {
    tmt_proc_tree_add(&trees[i], groups[i]);
    kill(-groups[i], SIGTERM);
    (void)tmt_proc_tree_signal(&trees[i], SIGTERM);
  }
  double start = tmt_now_sec();
  for (size_t left = n; left > 0 && tmt_now_sec() - start < GUARD_GRACE_SEC;) {
    poll(NULL, 0, 50);
    left = 0;
    for (size_t i = 0; i < n; i++) {
      /* an empty group is never looked at again: its number may be another one's later */
      if (!gone[i]) gone[i] = kill(-groups[i], 0) != 0 && errno == ESRCH;
      if (!gone[i] || tmt_proc_tree_signal(&trees[i], 0) > 0) left++;
    }
  }
  for (size_t i = 0; i < n; i++) {
    if (!gone[i]) tmt_proc_tree_kill(&trees[i], groups[i]);
    else (void)tmt_proc_tree_signal(&trees[i], SIGKILL);
  }
}

static void guard_main(int fd) {
  pid_t *groups = NULL;
  size_t n = 0, cap = 0;
  for (;;) {
    guard_note note;
    ssize_t got = read(fd, &note, sizeof(note)); /* whole: shorter than PIPE_BUF */
    if (got < 0 && errno == EINTR) continue;
    if (got != (ssize_t)sizeof(note)) break; /* tmtc is gone */
    if (note.running) {
      if (n == cap) {
        size_t ncap = cap ? cap * 2 : 64;
        pid_t *grown = (pid_t *)realloc(groups, ncap * sizeof(*grown));
        if (!grown) continue;
        groups = grown;
        cap = ncap;
      }
      groups[n++] = note.pgid;
    } else {
      for (size_t i = 0; i < n; i++) if (groups[i] == note.pgid) groups[i--] = groups[--n];
    }
  }
  guard_stop(groups, n);
}

/* Before any thread starts. Without a guard the run goes on as it is */
void tmt_guard_start(void) {
  if (g_guard_fd >= 0) return;
  int fds[2];
  if (pipe(fds) != 0) return;
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid == 0) {
    /* A session of its own, and no child of tmtc: what stops tmtc, or the tree it is in, must not
       stop the guard */
    setsid();
    if (fork() != 0) _exit(0);
    static const int ignored[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE };
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) signal(ignored[i], SIG_IGN);
    if (chdir("/") != 0) { /* it stays where it is */ }
    /* None of tmtc's descriptors: whoever reads its output waits for the last one to close */
    int in = dup2(fds[0], 3), null = open("/dev/null", O_RDWR);
    for (int fd = 0; fd < 3 && null >= 0; fd++) dup2(null, fd);
    long max = sysconf(_SC_OPEN_MAX);
    for (int fd = 4; fd < (max > 0 && max < 65536 ? (int)max : 65536); fd++) close(fd);
    if (in == 3) guard_main(in);
    _exit(0);
  }
  close(fds[0]);
  if (pid < 0) {
    close(fds[1]);
    return;
  }
  while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
  g_guard_fd = fds[1];
}

static void guard_tell(pid_t pgid, int running) {
  if (g_guard_fd < 0) return;
  guard_note note = { .pgid = pgid, .running = running };
  ssize_t w;
  do { w = write(g_guard_fd, &note, sizeof(note)); } while (w < 0 && errno == EINTR);
}

/* In the child, between setpgid and exec (it calls only what is safe there): said by the process
   itself, it is known however soon tmtc dies */
void tmt_guard_started(void) { guard_tell(getpid(), 1); }

/* In tmtc, before the ended process is reaped: until then its number is no other's */
void tmt_guard_ended(pid_t pgid) { guard_tell(pgid, 0); }
