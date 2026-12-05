#define _POSIX_C_SOURCE 200809L

#include "tmt_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#endif

static volatile sig_atomic_t g_interrupted_sig = 0;
static pthread_mutex_t g_spawn_mu = PTHREAD_MUTEX_INITIALIZER;

static void sig_handler(int sig) {
  g_interrupted_sig = sig;
}

void tmt_runner_install_signal_handlers(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = sig_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; /* no SA_RESTART so wait/poll wakes cleanly */
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  signal(SIGCHLD, SIG_DFL);
  signal(SIGPIPE, SIG_IGN);
}

bool tmt_runner_interrupted(uint32_t *out_code) {
  if (g_interrupted_sig == SIGINT) {
    if (out_code) *out_code = 130u;
    return true;
  }
  if (g_interrupted_sig == SIGTERM) {
    if (out_code) *out_code = 143u;
    return true;
  }
  return false;
}

extern char **environ;

/* Build child envp array in parent (async-signal-safe: no setenv after fork in multithreaded process) */
static char **build_child_envp(const char *const *extra_env) {
  size_t base_n = 0;
  if (environ) while (environ[base_n]) base_n++;
  size_t extra_n = 0;
  if (extra_env) while (extra_env[extra_n]) extra_n++;

  char **envp = (char **)calloc(base_n + extra_n + 1, sizeof(char *));
  if (!envp) return NULL;
  size_t out_n = 0;

  for (size_t i = 0; i < base_n; i++) {
    const char *eq = strchr(environ[i], '=');
    size_t klen = eq ? (size_t)(eq - environ[i]) : strlen(environ[i]);
    bool overridden = false;
    for (size_t j = 0; j < extra_n; j++) {
      if (strncmp(environ[i], extra_env[j], klen) == 0 && extra_env[j][klen] == '=') {
        overridden = true;
        break;
      }
    }
    if (!overridden) envp[out_n++] = environ[i];
  }
  for (size_t j = 0; j < extra_n; j++) {
    envp[out_n++] = (char *)extra_env[j];
  }
  envp[out_n] = NULL;
  return envp;
}

/* Sticky streaming scan for "[TMT_RT_ERR]" across chunk boundaries so later stderr cannot evict it */
static void scan_stderr_rt_err(const char *buf, size_t n, size_t *pos, bool *saw) {
  static const char pat[] = "[TMT_RT_ERR]";
  const size_t plen = sizeof(pat) - 1;
  if (*saw) return;
  size_t p = *pos;
  for (size_t i = 0; i < n; i++) {
    if (buf[i] == pat[p]) {
      p++;
      if (p == plen) { *saw = true; *pos = 0; return; }
    } else {
      p = (buf[i] == pat[0]) ? 1 : 0;
    }
  }
  *pos = p;
}

int tmt_runner_exec(const char *cmd, const char *cwd, const char *const *extra_env,
                    double timeout_sec, double kill_grace_sec, bool network_none,
                    tmt_proc_result *out) {
  memset(out, 0, sizeof(*out));
  double t0 = tmt_now_sec();

  char **child_envp = build_child_envp(extra_env);
  if (!child_envp) {
    out->spawn_failed = true;
    return -1;
  }

  /* Serialize pipe()+FD_CLOEXEC+fork() so concurrent worker threads never leak pipe FDs */
  pthread_mutex_lock(&g_spawn_mu);
  int err_pipe[2];
  if (pipe(err_pipe) != 0) {
    pthread_mutex_unlock(&g_spawn_mu);
    free(child_envp);
    out->spawn_failed = true;
    return -1;
  }
  fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
  fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);
  fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

  pid_t pid = fork();
  if (pid < 0) {
    pthread_mutex_unlock(&g_spawn_mu);
    free(child_envp);
    close(err_pipe[0]);
    close(err_pipe[1]);
    out->spawn_failed = true;
    return -1;
  }

  if (pid == 0) {
    /* Dedicated process group so timeout/interrupt reaps all grandchildren */
    setpgid(0, 0);
    close(err_pipe[0]);
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
    int devnull_w = open("/dev/null", O_WRONLY);
    if (devnull_w >= 0) { dup2(devnull_w, STDOUT_FILENO); close(devnull_w); }
    dup2(err_pipe[1], STDERR_FILENO);
    close(err_pipe[1]);

    if (cwd && cwd[0] && chdir(cwd) != 0) _exit(126);

    if (network_none) {
#ifdef __APPLE__
      const char *profile = "(version 1)(allow default)(deny network-outbound)(allow network-outbound (local ip))";
      char *argv_net[] = { "sandbox-exec", "-p", (char *)profile, "/bin/sh", "-c", (char *)cmd, NULL };
      execve("/usr/bin/sandbox-exec", argv_net, child_envp);
      _exit(126); /* fail closed if sandbox-exec unavailable */
#else
      char *argv_net[] = { "unshare", "--user", "--map-root-user", "--net", "/bin/sh", "-c", (char *)cmd, NULL };
      execve("/usr/bin/unshare", argv_net, child_envp);
      _exit(126);
#endif
    } else {
      char *argv_sh[] = { "sh", "-c", (char *)cmd, NULL };
      execve("/bin/sh", argv_sh, child_envp);
      _exit(127);
    }
  }

  close(err_pipe[1]);
  pthread_mutex_unlock(&g_spawn_mu);
  free(child_envp);
  setpgid(pid, pid);

  int kq = -1;
#ifdef __APPLE__
  kq = kqueue();
  if (kq >= 0) {
    fcntl(kq, F_SETFD, FD_CLOEXEC);
    struct kevent kev;
    EV_SET(&kev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(kq, &kev, 1, NULL, 0, NULL) < 0) {
      close(kq);
      kq = -1;
    }
  }
#endif

  size_t err_len = 0;
  size_t rt_err_pos = 0;
  bool err_eof = false;
  bool sent_term = false;
  double term_sent_at = 0.0;
  int status = 0;
  bool reaped = false;
  bool status_valid = false;

  while (!reaped) {
    /* Drain stderr pipe with bounded chunks per iteration so waitpid/timeout are never starved */
    for (int chunk = 0; chunk < 16 && !err_eof; chunk++) {
      char buf[512];
      ssize_t r = read(err_pipe[0], buf, sizeof(buf));
      if (r > 0) {
        scan_stderr_rt_err(buf, (size_t)r, &rt_err_pos, &out->saw_rt_err);
        if (err_len + (size_t)r < sizeof(out->stderr_tail)) {
          memcpy(out->stderr_tail + err_len, buf, (size_t)r);
          err_len += (size_t)r;
          out->stderr_tail[err_len] = '\0';
        } else {
          size_t keep = sizeof(out->stderr_tail) - 1;
          size_t take = (size_t)r > keep ? keep : (size_t)r;
          memmove(out->stderr_tail, out->stderr_tail + take, keep - take);
          memcpy(out->stderr_tail + (keep - take), buf + ((size_t)r - take), take);
          out->stderr_tail[keep] = '\0';
          err_len = keep;
        }
      } else if (r == 0) {
        err_eof = true;
        close(err_pipe[0]);
        err_pipe[0] = -1;
        break;
      } else {
        if (errno == EINTR) continue;
        break; /* EAGAIN / EWOULDBLOCK */
      }
    }

    /* Detect child exit without reaping first so its PID/PGID cannot be reused before group SIGKILL */
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    int wid = waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT);
    if (wid == 0 && si.si_pid == pid) {
      if (sent_term || g_interrupted_sig != 0) {
        /* Ensure no orphan grandchildren survive in the process group while PGID is still valid */
        kill(-pid, SIGKILL);
      }
      pid_t wr;
      while ((wr = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
      status_valid = (wr == pid);
      reaped = true;
      break;
    } else if (wid < 0 && errno == ECHILD) {
      /* Child was already reaped externally; exit status is unknown, do not signal PGID */
      status_valid = false;
      reaped = true;
      break;
    }

    double now = tmt_now_sec();
    bool need_kill = (g_interrupted_sig != 0) || (timeout_sec > 0.0 && (now - t0) >= timeout_sec);
    if (need_kill && !sent_term) {
      if (timeout_sec > 0.0 && (now - t0) >= timeout_sec) out->timed_out = true;
      kill(-pid, SIGTERM);
      sent_term = true;
      term_sent_at = now;
    } else if (sent_term && (now - term_sent_at) >= (kill_grace_sec > 0.0 ? kill_grace_sec : 0.1)) {
      kill(-pid, SIGKILL);
      out->forced_kill = true;
      pid_t wr;
      while ((wr = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
      status_valid = (wr == pid);
      reaped = true;
      break;
    }

    int wait_ms = 20;
    if (!err_eof) {
      struct pollfd pfds[2];
      nfds_t nfds = 0;
      pfds[nfds].fd = err_pipe[0];
      pfds[nfds].events = POLLIN;
      nfds++;
      if (kq >= 0) {
        pfds[nfds].fd = kq;
        pfds[nfds].events = POLLIN;
        nfds++;
      }
      poll(pfds, nfds, wait_ms);
    } else if (kq >= 0) {
      struct pollfd pfd = { .fd = kq, .events = POLLIN };
      poll(&pfd, 1, wait_ms);
    } else {
      poll(NULL, 0, wait_ms);
    }
  }

  /* Drain remaining buffered stderr until EAGAIN/EOF (capped at 1 MiB so orphan writers cannot starve parent) */
  if (!err_eof && err_pipe[0] >= 0) {
    for (int chunk = 0; chunk < 4096; chunk++) {
      char buf[256];
      ssize_t r = read(err_pipe[0], buf, sizeof(buf));
      if (r < 0) {
        if (errno == EINTR) continue;
        break; /* EAGAIN / EWOULDBLOCK */
      }
      if (r == 0) break;
      scan_stderr_rt_err(buf, (size_t)r, &rt_err_pos, &out->saw_rt_err);
      if (err_len + (size_t)r < sizeof(out->stderr_tail)) {
        memcpy(out->stderr_tail + err_len, buf, (size_t)r);
        err_len += (size_t)r;
        out->stderr_tail[err_len] = '\0';
      } else {
        size_t keep = sizeof(out->stderr_tail) - 1;
        size_t take = (size_t)r > keep ? keep : (size_t)r;
        memmove(out->stderr_tail, out->stderr_tail + take, keep - take);
        memcpy(out->stderr_tail + (keep - take), buf + ((size_t)r - take), take);
        out->stderr_tail[keep] = '\0';
        err_len = keep;
      }
    }
    close(err_pipe[0]);
  }
  if (kq >= 0) close(kq);

  out->elapsed_sec = tmt_now_sec() - t0;
  if (!status_valid) {
    out->spawn_failed = true;
    out->exit_code = -1;
    return -1;
  }
  if (out->timed_out && !out->forced_kill) {
    out->grace_exited = true;
  }
  if (WIFEXITED(status)) {
    out->exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    out->term_sig = WTERMSIG(status);
    out->exit_code = 128 + out->term_sig;
  }
  return 0;
}
