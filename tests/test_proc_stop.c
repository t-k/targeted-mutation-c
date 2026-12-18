/* Host-safe unit tests for proc_stop.c with mocked kill() that only records destinations.
   Never sends a real OS signal, so it can safely run on a user's login session. */

#define TMT_PROC_STOP_MOCK
#include "../src/c/proc_stop.c"

#include <assert.h>
#include <stdio.h>

typedef struct {
  pid_t pid;
  int sig;
} sig_record;

#define MAX_PROCS 32
#define MAX_RECS  256

static proc_row g_procs[MAX_PROCS];
static size_t g_proc_count = 0;
static bool g_table_unreadable = false;
static bool g_root_exited = false;
static double g_now = 10.0;
static uint64_t g_clock = 1000;
static sig_record g_recs[MAX_RECS];
static size_t g_rec_count = 0;

static void reset_mock(void) {
  memset(g_procs, 0, sizeof(g_procs));
  g_proc_count = 0;
  g_table_unreadable = false;
  g_root_exited = false;
  g_now += 100.0; /* advance past process_table()'s static last_began cache */
  g_clock = 1000;
  g_rec_count = 0;
}

static void add_proc(pid_t pid, pid_t ppid, pid_t pgid, uint64_t start, bool zombie, bool stopped) {
  assert(g_proc_count < MAX_PROCS);
  g_procs[g_proc_count++] = (proc_row){
    .pid = pid, .ppid = ppid, .pgid = pgid, .start = start,
    .zombie = zombie, .stopped = stopped,
  };
}

static proc_row *find_mock_proc(pid_t pid) {
  for (size_t i = 0; i < g_proc_count; i++) {
    if (g_procs[i].pid == pid) return &g_procs[i];
  }
  return NULL;
}

static int mock_kill(pid_t pid, int sig) {
  if (sig != 0) {
    assert(g_rec_count < MAX_RECS);
    g_recs[g_rec_count++] = (sig_record){ .pid = pid, .sig = sig };
  }
  if (pid < 0) {
    bool found = false;
    pid_t pg = -pid;
    for (size_t i = 0; i < g_proc_count; i++) {
      if (g_procs[i].pgid == pg && !g_procs[i].zombie) {
        found = true;
        if (sig == SIGSTOP) g_procs[i].stopped = true;
        if (sig == SIGKILL) g_procs[i].zombie = true;
      }
    }
    if (!found) { errno = ESRCH; return -1; }
    return 0;
  }
  proc_row *p = find_mock_proc(pid);
  if (!p || p->zombie) { errno = ESRCH; return -1; }
  if (sig == SIGSTOP) p->stopped = true;
  if (sig == SIGKILL) p->zombie = true;
  return 0;
}

static pid_t mock_getpgid(pid_t pid) {
  proc_row *p = find_mock_proc(pid);
  if (!p) { errno = ESRCH; return -1; }
  return p->pgid;
}

static int mock_waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options) {
  (void)idtype;
  (void)options;
  memset(infop, 0, sizeof(*infop));
  if (g_root_exited) infop->si_pid = (pid_t)id;
  return 0;
}

static int mock_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  (void)fds; (void)nfds; (void)timeout;
  g_now += 0.002;
  return 0;
}

static double mock_now_sec(void) {
  g_now += 0.001;
  return g_now;
}

static bool mock_look_up(pid_t pid, proc_row *row) {
  proc_row *p = find_mock_proc(pid);
  if (!p) { errno = ESRCH; return false; }
  *row = *p;
  return true;
}

static proc_row *mock_read_table(size_t *count, bool *missed) {
  *missed = false;
  if (g_table_unreadable) { *count = 0; return NULL; }
  proc_row *copy = (proc_row *)malloc((g_proc_count + 1) * sizeof(*copy));
  assert(copy != NULL);
  memcpy(copy, g_procs, g_proc_count * sizeof(*copy));
  *count = g_proc_count;
  return copy;
}

static uint64_t mock_start_clock(void) { return g_clock; }
static uint64_t mock_start_of_now(void) { return g_clock; }

static bool saw_signal(pid_t pid, int sig) {
  for (size_t i = 0; i < g_rec_count; i++) {
    if (g_recs[i].pid == pid && g_recs[i].sig == sig) return true;
  }
  return false;
}

static bool saw_any_signal_to(pid_t pid) {
  for (size_t i = 0; i < g_rec_count; i++) {
    if (g_recs[i].pid == pid) return true;
  }
  return false;
}

static void test_tree_stop_and_unrelated_isolation(void) {
  reset_mock();
  pid_t self = getpid();
  pid_t root = 50000;
  /* Unrelated processes: init, self, old desktop process, newer unrelated process */
  add_proc(1, 0, 1, 1, false, false);
  add_proc(self, 1, self, 50, false, false);
  add_proc(40000, 1, 40000, 100, false, false);
  add_proc(60000, 1, 60000, 1200, false, false);
  /* Command tree: root, child in same group, grandchild moved to its own group */
  add_proc(root, self, root, 1000, false, false);
  add_proc(50001, root, root, 1005, false, false);
  add_proc(50002, 50001, 50002, 1010, false, false);

  tmt_proc_tree tree;
  memset(&tree, 0, sizeof(tree));
  tree.not_before = 1000;

  /* Step 1: SIGTERM goes to root and child, NOT grandchild (left_to_other while 50001 lives),
     and NEVER to unrelated processes */
  tmt_stop st = tmt_stop_step(&tree, root, 2.0, false);
  assert(st == TMT_STOP_GOING);
  assert(saw_signal(root, SIGTERM));
  assert(saw_signal(50001, SIGTERM));
  assert(!saw_signal(50002, SIGTERM));
  assert(!saw_any_signal_to(1));
  assert(!saw_any_signal_to(self));
  assert(!saw_any_signal_to(40000));
  assert(!saw_any_signal_to(60000));

  /* Parent of separate-group grandchild exits -> grandchild now gets SIGTERM */
  find_mock_proc(50001)->zombie = true;
  st = tmt_stop_step(&tree, root, 2.0, false);
  assert(st == TMT_STOP_GOING);
  assert(saw_signal(50002, SIGTERM));

  /* Grace expires -> SIGSTOP + SIGKILL to group and remaining tree, still never unrelated */
  g_now += 3.0;
  st = tmt_stop_step(&tree, root, 2.0, false);
  assert(st == TMT_STOP_FORCED);
  assert(saw_signal(-root, SIGKILL));
  assert(saw_signal(50002, SIGKILL));
  assert(!saw_any_signal_to(1));
  assert(!saw_any_signal_to(self));
  assert(!saw_any_signal_to(40000));
  assert(!saw_any_signal_to(60000));

  tmt_proc_tree_free(&tree);
  printf("[test_proc_stop] tree stop and unrelated process isolation OK.\n");
}

static void test_already_ended_left_alone(void) {
  reset_mock();
  pid_t root = 51000;
  add_proc(root, getpid(), root, 1000, false, false);
  g_root_exited = true;

  tmt_proc_tree tree;
  memset(&tree, 0, sizeof(tree));
  tree.not_before = 1000;

  tmt_stop st = tmt_stop_step(&tree, root, 2.0, false);
  assert(st == TMT_STOP_LEFT);
  assert(g_rec_count == 0);

  tmt_proc_tree_free(&tree);
  printf("[test_proc_stop] already-ended command left alone OK.\n");
}

static void test_blind_table_group_fallback(void) {
  reset_mock();
  pid_t root = 52000;
  add_proc(root, getpid(), root, 1000, false, false);
  add_proc(40000, 1, 40000, 100, false, false);
  g_table_unreadable = true;

  tmt_proc_tree tree;
  memset(&tree, 0, sizeof(tree));
  tree.not_before = 1000;

  tmt_stop st = tmt_stop_step(&tree, root, 0.2, false);
  assert(st == TMT_STOP_GOING);
  /* Wait past the blind delay so group SIGTERM fires */
  g_now += 0.1;
  st = tmt_stop_step(&tree, root, 0.2, false);
  assert(st == TMT_STOP_GOING);
  assert(saw_signal(-root, SIGTERM));
  assert(!saw_any_signal_to(40000));

  /* Wait past grace -> group SIGKILL fires */
  g_now += 0.5;
  st = tmt_stop_step(&tree, root, 0.2, false);
  assert(st == TMT_STOP_FORCED);
  assert(saw_signal(-root, SIGKILL));
  assert(!saw_any_signal_to(40000));

  tmt_proc_tree_free(&tree);
  printf("[test_proc_stop] blind table group fallback OK.\n");
}

int main(void) {
  test_tree_stop_and_unrelated_isolation();
  test_already_ended_left_alone();
  test_blind_table_group_fallback();
  return 0;
}
