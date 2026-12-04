#define _POSIX_C_SOURCE 200809L

#include "tmt_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t g_interrupted_sig = 0;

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

int tmt_runner_exec(const char *cmd, const char *cwd, const char *const *extra_env,
                    double timeout_sec, double kill_grace_sec, bool network_none,
                    tmt_proc_result *out) {
  memset(out, 0, sizeof(*out));
  double t0 = tmt_now_sec();

  int err_pipe[2];
  if (pipe(err_pipe) != 0) {
    out->spawn_failed = true;
    return -1;
  }
  fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

  pid_t pid = fork();
  if (pid < 0) {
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
    if (extra_env) {
      for (int i = 0; extra_env[i]; i++) {
        const char *eq = strchr(extra_env[i], '=');
        if (eq) {
          char k[256];
          size_t kl = (size_t)(eq - extra_env[i]);
          if (kl < sizeof(k)) {
            memcpy(k, extra_env[i], kl);
            k[kl] = '\0';
            setenv(k, eq + 1, 1);
          }
        }
      }
    }

    if (network_none) {
#ifdef __APPLE__
      const char *profile = "(version 1)(allow default)(deny network-outbound)(allow network-outbound (local ip))";
      execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", profile, "/bin/sh", "-c", cmd, (char *)NULL);
      _exit(126); /* fail closed if sandbox-exec unavailable */
#else
      execl("/usr/bin/unshare", "unshare", "--user", "--map-root-user", "--net",
            "/bin/sh", "-c", cmd, (char *)NULL);
      _exit(126);
#endif
    } else {
      execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
      _exit(127);
    }
  }

  setpgid(pid, pid);
  close(err_pipe[1]);

  size_t err_len = 0;
  bool sent_term = false;
  double term_sent_at = 0.0;
  int status = 0;
  bool reaped = false;

  while (!reaped) {
    /* Drain stderr pipe */
    char buf[512];
    ssize_t r = read(err_pipe[0], buf, sizeof(buf));
    if (r > 0) {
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

    pid_t wp = waitpid(pid, &status, WNOHANG);
    if (wp == pid) {
      reaped = true;
      if (sent_term || g_interrupted_sig != 0) {
        /* Ensure no orphan grandchildren survive in the process group */
        kill(-pid, SIGKILL);
      }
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
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
      reaped = true;
      break;
    }

    struct pollfd pfd = { .fd = err_pipe[0], .events = POLLIN };
    poll(&pfd, 1, 20);
  }

  /* Drain any remaining stderr */
  for (;;) {
    char buf[256];
    ssize_t r = read(err_pipe[0], buf, sizeof(buf));
    if (r <= 0) break;
    if (err_len + (size_t)r < sizeof(out->stderr_tail)) {
      memcpy(out->stderr_tail + err_len, buf, (size_t)r);
      err_len += (size_t)r;
      out->stderr_tail[err_len] = '\0';
    }
  }
  close(err_pipe[0]);

  out->elapsed_sec = tmt_now_sec() - t0;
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
