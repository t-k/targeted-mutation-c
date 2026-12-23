#!/usr/bin/env python3
"""Regression tests of the probe runtime and the command runner for v0.24.

Runtime: test doubles of close/write/open, probes in signal handlers, exit() and fork() in one.
Runner: --network none, SIGHUP/SIGQUIT, SIGPIPE, a tmtc run by the tests of another, and (Linux only)
removal of a tree with a mount in it.

Usage: cli_runtime_runner_v024.py <tmtc> [case...]
"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import platform
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback

TMTC = str(Path(sys.argv[1]).resolve())
ROOT = Path(__file__).resolve().parents[1]
MAC = platform.system() == "Darwin"
CC = os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if MAC else "cc")
ENV = dict(os.environ, TMT_REAL_CC=CC, TMT_PROGRESS_INTERVAL_SEC="0")
for name in ("TMT_C_MUTANT", "TMT_C_TRACE_DIR"):
    ENV.pop(name, None)

STRONG = "int small(int a);\nint small(int a) { return a < 3; }\n"
STRONG_TEST = "int small(int a);\nint main(void) { return small(2) == 1 && small(3) == 0 ? 0 : 1; }\n"
CMP_RULES = ["--rule", "comparison-boundary", "--rule", "comparison-negation"]


def analyze(proj, *args, env=ENV):
    r = subprocess.run([TMTC, "analyze", "--no-config", "--dir", ".", "--format", "json", *args], cwd=proj, env=env,
                       capture_output=True, text=True, timeout=300)
    return r, (json.loads(r.stdout) if r.stdout.startswith("{") else {})


def counts(rep):
    return {k: rep["summary"][k] for k in ("killed", "survived", "incomplete")}


def cc(out, *args):
    subprocess.run([CC, "-std=c11", *map(str, args), "-lm", "-lpthread", "-o", str(out)], check=True, timeout=120)


# ---- Test doubles of what the runtime used to call ----

def doubles(tmp):
    """A test that counts the calls of its own close/write/open must not count the runtime's."""
    close_body = "int finish(int fd, int level) { hot = level >= 3; return close(fd); }"
    cases = {
        "close": (close_body, "int close(int fd) { (void)fd; calls++; return 0; }", []),
        "write": ("int finish(int fd, int level) { hot = level >= 3; return (int)write(fd, \"x\", 1) - 1; }",
                  "ssize_t write(int fd, const void *p, size_t n) { (void)fd; (void)p; calls++; return (ssize_t)n; }", []),
        "open": ("int finish(int fd, int level) { hot = level >= 3; return open(\"/nowhere\", O_RDONLY) - fd; }",
                 "int open(const char *p, int f, ...) { (void)p; (void)f; calls++; return 5; }", []),
    }
    if not MAC:
        cases["wrap"] = (close_body, "int __wrap_close(int fd);\nint __wrap_close(int fd) { (void)fd; calls++; return 0; }",
                         ["-Wl,--wrap=close"])
    for name, (body, double, flags) in cases.items():
        proj = tmp / name
        proj.mkdir()
        head = "#include <fcntl.h>\n#include <unistd.h>\n"
        (proj / "lib.c").write_text(f"{head}int hot;\nint finish(int fd, int level);\n{body}\n")
        (proj / "t.c").write_text(f"{head}int finish(int fd, int level);\nstatic int calls;\n{double}\n"
                                  "int main(void) { calls = 0; if (finish(5, 3) != 0) return 1; return calls == 1 ? 0 : 2; }\n")
        args = ["--include", "lib.c", *CMP_RULES,
                "--build-cmd", " ".join(["$CC -D_DEFAULT_SOURCE lib.c t.c", *flags, "-o t"]), "--test-cmd", "./t"]
        # The test does not look at `hot`: no mutant of the comparison can fail it
        for mode in ([], ["--source-only"]):
            r, rep = analyze(proj, *mode, *args)
            assert r.returncode == 2 and counts(rep) == {"killed": 0, "survived": 2, "incomplete": 0}, \
                (name, mode, r.returncode, rep.get("summary"), r.stderr)


# ---- Probes in signal handlers ----

def handler_campaign(tmp):
    """A comparison in a signal handler is judged as a rebuild from source judges it."""
    (tmp / "lib.c").write_text(
        "#include <signal.h>\nint count; volatile sig_atomic_t done;\nvoid on_tick(int s);\n"
        "void on_tick(int s) { (void)s; if (done) return; count++; if (count >= 10) done = 1; }\n"
        "double iterate(double x, double limit);\n"
        "double iterate(double x, double limit) { if (x < limit) return x * 0.5 + 1.0; return limit; }\n")
    (tmp / "t.c").write_text(
        "#include <signal.h>\n#include <string.h>\n#include <sys/time.h>\nextern int count;\n"
        "extern volatile sig_atomic_t done; void on_tick(int s); double iterate(double x, double limit);\n"
        "int main(void) { struct sigaction s; memset(&s, 0, sizeof(s)); s.sa_handler = on_tick; sigaction(SIGALRM, &s, 0);\n"
        "  struct itimerval v = {{0, 2000}, {0, 2000}}; setitimer(ITIMER_REAL, &v, 0); double x = 0;\n"
        "  while (!done) x = iterate(x, 1.5);\n"
        "  return x > 1.0 && count == 10 ? 0 : 1; }\n")
    args = ["--include", "lib.c", *CMP_RULES, "--build-cmd", "$CC -D_DEFAULT_SOURCE lib.c t.c -o t", "--test-cmd", "./t"]
    seen = []
    for mode in ([], ["--source-only"]):
        r, rep = analyze(tmp, *mode, *args)
        assert r.returncode in (0, 2) and rep["summary"]["incomplete"] == 0, (mode, r.returncode, rep.get("summary"), r.stderr)
        seen.append(sorted((f["line"], f["rule"], f["verdict"] == "killed") for f in rep["findings"]))
    # Both mutants of `count >= 10` (line 4) are killed: count ends as 11 or 1
    assert seen[0] == seen[1] and [k for line, _, k in seen[0] if line == 4] == [True, True], seen


HANDLER_C = r'''
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include "tmt_c_rt.h"
static _Atomic unsigned long hits; /* probes of site 1 that returned */
static _Atomic unsigned fires;
static volatile sig_atomic_t stop;
static const char *mode;
static int replay;
static void probe(double v) {
  errno = 77;
  (void)tmt_rt_gate_f64(1, v, 0.5, TMT_OP_LT);
  if (errno != 77) _exit(9);
  atomic_fetch_add(&hits, 1);
}
static void on_tick(int s) {
  (void)s;
  int was = errno;
  unsigned n = atomic_fetch_add(&fires, 1) + 1;
  if (!strcmp(mode, "exit") && n == 3) exit(0);
  if (!strcmp(mode, "fork") && n <= 5) {
    pid_t p = fork();
    if (p == 0) { probe(0.25); (void)tmt_rt_gate_i32(2, 5, 5, TMT_OP_LE); exit(0); }
    int st = 1;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) {}
    if (st != 0) _exit(8);
  }
  for (int i = 0; i < 3; i++) probe(i);
  if (tmt_rt_gate_i32(2, 5, 5, TMT_OP_LE) != !replay) _exit(7);
  if (n >= 100) stop = 1;
  errno = was;
}
static void *work(void *a) { (void)a; for (unsigned i = 0; !stop; i++) probe(i & 1); return NULL; }
int main(int argc, char **argv) {
  mode = argc > 1 ? argv[1] : "count";
  replay = getenv("TMT_C_MUTANT") != NULL;
  tmt_rt_register_build(0x1234, 3);
  struct sigaction s;
  memset(&s, 0, sizeof(s));
  s.sa_handler = on_tick;
  s.sa_flags = SA_RESTART;
  sigaction(SIGALRM, &s, NULL);
  struct itimerval v = {{0, 1000}, {0, 1000}}, off = {{0, 0}, {0, 0}};
  setitimer(ITIMER_REAL, &v, NULL);
  int threads = !strcmp(mode, "threads") ? 4 : 0;
  pthread_t t[4];
  for (int i = 0; i < threads; i++) pthread_create(&t[i], NULL, work, NULL);
  work(NULL);
  for (int i = 0; i < threads; i++) pthread_join(t[i], NULL);
  setitimer(ITIMER_REAL, &off, NULL);
  signal(SIGALRM, SIG_IGN);
  printf("%lu\n", atomic_load(&hits));
  return 0;
}
'''


def handler_runtime(tmp):
    """The runtime alone: a handler that interrupts a probe loses nothing, hangs nowhere, changes no errno."""
    (tmp / "h.c").write_text(HANDLER_C)
    rt = ROOT / "src/runtime"
    app = tmp / "h"
    cc(app, "-O2", "-D_DEFAULT_SOURCE", "-I", rt, tmp / "h.c", rt / "tmt_c_rt.c", rt / "tmt_c_rt_core.c")

    def run(job):
        k, mode, mutant = job
        trace = tmp / f"trace-{mode}-{k}-{bool(mutant)}"
        trace.mkdir()
        env = dict(ENV, TMT_C_TRACE_DIR=str(trace))
        if mutant:
            env["TMT_C_MUTANT"] = mutant
        r = subprocess.run([str(app), mode], env=env, capture_output=True, text=True, timeout=60)
        names = sorted(p.name for p in trace.iterdir())
        ctx = (job, r, names)
        assert r.returncode == 0 and not r.stderr and not any(n.endswith((".fail", ".tmp")) for n in names), ctx
        assert all(p.stat().st_size == 0 for p in trace.glob("rt-status-*")), ctx
        done = list(trace.glob("*.done"))
        ends = [p.read_text().splitlines()[-1].split("\t") for p in done]
        assert done and all(e[0] == "END" and e[3:] == ["0", "0", "0"] for e in ends), (ctx, ends)
        if mode == "fork":
            assert len(done) == 6, ctx
        if mutant:
            assert {p.read_text() for p in trace.glob("ev-*.reached")} == {"R\n"}, ctx
            assert {p.read_text() for p in trace.glob("ev-*.diverged")} == {"D\n"}, ctx
        elif mode in ("count", "threads"):
            late = bool(list(trace.glob("rt-late-*")))
            site = next(l.split("\t") for l in done[0].read_text().splitlines() if l.startswith("S\t1\t"))
            # Every probe is in the count (or the run says that some are not)
            assert int(site[4]) == int(r.stdout) or (late and int(site[4]) < int(r.stdout)), (ctx, site)
            return late
        return False

    # Site 2, `<=` replaced by `<`: abi:build:site:rule:op:signed:param
    mutant = "1:0000000000001234:2:1:1:1:0000000000000000"
    jobs = [(k, mode, m) for mode, n in (("count", 6), ("threads", 6), ("exit", 20), ("fork", 6)) for k in range(n)
            for m in (None, mutant)]
    with ThreadPoolExecutor(4) as pool:
        late = list(pool.map(run, jobs))
    assert not any(l for l, j in zip(late, jobs) if j[1] == "count"), "one thread's handler has room for what it saw"


LOCKED_C = r'''
/* tmt_c_rt.c is built to call this in place of its core function, which it does with its lock held: a
   signal sent here always interrupts a probe there */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "tmt_c_rt.h"
void raise_in_record(tmt_rt_slot *s, uint32_t dom, uint32_t op, uint64_t lhs, uint64_t rhs);
static const char *mode;
static volatile sig_atomic_t armed, ran;
static void probes(int n) { for (int i = 0; i < n; i++) (void)tmt_rt_gate_f64(1, i, 0.5, TMT_OP_LT); }
void raise_in_record(tmt_rt_slot *s, uint32_t dom, uint32_t op, uint64_t lhs, uint64_t rhs) {
  if (armed) { armed = 0; kill(getpid(), SIGUSR1); }
  tmt_rt_slot_record_u64(s, dom, op, lhs, rhs);
}
static void on_signal(int sig) {
  (void)sig;
  ran = 1;
  probes(!strcmp(mode, "full") ? 100 : 10);
  if (!strcmp(mode, "exit")) exit(0);
  if (!strncmp(mode, "fork", 4)) {
    pid_t p = fork();
    if (p == 0) {
      if (!strcmp(mode, "fork")) return; /* goes on with the interrupted probe, as the parent does */
      probes(3);
      exit(0);
    }
    int st = 1;
    if (waitpid(p, &st, 0) != p || st != 0) _exit(8);
  }
}
int main(int argc, char **argv) {
  mode = argc > 1 ? argv[1] : "";
  tmt_rt_register_build(0x1234, 3);
  signal(SIGUSR1, on_signal);
  probes(5);
  armed = 1;
  (void)tmt_rt_gate_i32(2, 5, 5, TMT_OP_LE);
  probes(5);
  if (!strcmp(mode, "plain-fork")) { /* outside the handler: the child has the lock to itself */
    pid_t p = fork();
    if (p == 0) { probes(3); exit(0); }
    int st = 1;
    if (waitpid(p, &st, 0) != p || st != 0) _exit(8);
  }
  return ran ? 0 : 7;
}
'''


def handler_in_lock(tmp):
    """Every probe, exit() and fork() of a handler that interrupted a probe holding the runtime's lock."""
    (tmp / "l.c").write_text(LOCKED_C)
    rt = ROOT / "src/runtime"
    subprocess.run([CC, "-std=c11", "-O2", "-Dtmt_rt_slot_record_u64=raise_in_record", "-I", str(rt), "-c",
                    str(rt / "tmt_c_rt.c"), "-o", str(tmp / "rt.o")], check=True, timeout=120)
    app = tmp / "l"
    cc(app, "-O2", "-D_DEFAULT_SOURCE", "-I", rt, tmp / "l.c", tmp / "rt.o", rt / "tmt_c_rt_core.c")
    # The counts of site 1 in the .done files, and whether the run says that observations are missing
    cases = [("probe", [20], False), ("plain-fork", [3, 20], False), ("fork-exit", [3, 20], True), ("exit", [15], True),
             ("full", [74], True)]
    if not MAC:  # macOS ends (SIGTRAP) every fork child that returns from the handler it was made in
        cases.append(("fork", [5, 20], False))
    for mode, want, late in cases:
        trace = tmp / mode
        trace.mkdir()
        r = subprocess.run([str(app), mode], env=dict(ENV, TMT_C_TRACE_DIR=str(trace)), capture_output=True, text=True, timeout=20)
        lines = [p.read_text().splitlines() for p in trace.glob("*.done")]
        seen = sorted(int(l.split("\t")[4]) for f in lines for l in f if l.startswith("S\t1\t"))
        ctx = (mode, r, seen, sorted(p.name for p in trace.iterdir()))
        assert r.returncode == 0 and not r.stderr and seen == want, ctx
        assert all(f[-1].split("\t")[3:] == ["0", "0", "0"] for f in lines), ctx
        assert bool(list(trace.glob("rt-late-*"))) == late, ctx


# ---- Runner ----

NET_C = r'''
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
int f(int a);
static int unix_pair(const char *path) {
  struct sockaddr_un a;
  memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(a.sun_path)) return 0; /* no such socket can be made at all */
  strcpy(a.sun_path, path);
  int s = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
  int rc = bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1) || connect(c, (struct sockaddr *)&a, sizeof(a));
  if (rc) perror(path);
  close(c);
  close(s);
  unlink(path);
  return rc;
}
int main(void) {
  if (f(4) != 1 || f(5) != 0) return 1;
  if ((long)geteuid() != atol(getenv("WANT_UID")) || (long)getegid() != atol(getenv("WANT_GID"))) return 2;
  char p[512];
  snprintf(p, sizeof(p), "%s/s", getenv("TMPDIR"));
  if (unix_pair(p)) return 3;
  snprintf(p, sizeof(p), "s.%ld", (long)getpid());
  if (unix_pair(p)) return 4;
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t n = sizeof(a);
  int s = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
  if (bind(s, (struct sockaddr *)&a, n) || listen(s, 1) || getsockname(s, (struct sockaddr *)&a, &n) ||
      connect(c, (struct sockaddr *)&a, n)) { perror("loopback"); return 5; }
  close(c);
  close(s);
  a.sin_port = htons(9);
  inet_pton(AF_INET, "192.0.2.1", &a.sin_addr); /* TEST-NET-1: no one is there, were it let out */
  for (int udp = 0; udp < 2; udp++) {
    s = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
    int rc = udp ? (int)sendto(s, "x", 1, 0, (struct sockaddr *)&a, sizeof(a)) : connect(s, (struct sockaddr *)&a, sizeof(a));
    int why = errno;
    close(s);
    if (rc >= 0 || (why != EPERM && why != ENETUNREACH)) { fprintf(stderr, "udp=%d rc=%d errno=%d\n", udp, rc, why); return 6; }
  }
#ifdef __APPLE__
  struct sockaddr_un d;
  memset(&d, 0, sizeof(d));
  d.sun_family = AF_UNIX;
  strcpy(d.sun_path, "/var/run/mDNSResponder"); /* it would look names up outside */
  s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (connect(s, (struct sockaddr *)&d, sizeof(d)) == 0 || errno != EPERM) return 7;
#endif
  return 0;
}
'''


def network_none(tmp):
    """Loopback and the program's own UNIX sockets work, as the same user; nothing outside is reached."""
    (tmp / "lib.c").write_text("int f(int a);\nint f(int a) { return a < 5; }\n")
    (tmp / "t.c").write_text(NET_C)
    env = dict(ENV, WANT_UID=str(os.geteuid()), WANT_GID=str(os.getegid()))
    args = ["--include", "lib.c", "--network", "none", "--build-cmd", "$CC -D_DEFAULT_SOURCE lib.c t.c -o t", "--test-cmd", "./t"]
    for mode in ([], ["--source-only"]):
        r, rep = analyze(tmp, *mode, *args, env=env)
        if not MAC and "needs an unprivileged user and network namespace" in r.stderr + r.stdout:
            assert r.returncode == 1 and not (rep.get("summary") or {}).get("killed"), (r.returncode, r.stderr)
            print("[v024] SKIP --network none: no user and network namespace here (it stopped the run, as it should)")
            return
        assert r.returncode == 0 and rep["summary"]["killed"] >= 4 and rep["summary"]["incomplete"] == 0, \
            (mode, r.returncode, r.stdout[:600], r.stderr)


def project(proj, test="./t"):
    (proj / "a.c").write_text(STRONG)
    (proj / "t.c").write_text(STRONG_TEST)
    (proj / "Makefile").write_text("t: a.o t.c\n\t$(CC) t.c a.o -o t\na.o: a.c\n\t$(CC) -c a.c -o a.o\n")
    return ["--include", "a.c", "--build-cmd", "make", "--test-cmd", test]


def stop_signals(tmp):
    """SIGHUP and SIGQUIT stop what runs and clean up like SIGTERM; one ignored at the start stays so."""
    def one(name, code, ignored):
        proj = tmp / f"{name}-{ignored}"
        (proj / "tmp").mkdir(parents=True)
        sig = getattr(signal, name)
        # The test says which process it is, and stays until it is stopped (unless tmtc is to go on)
        test = "echo $$ >> pids; " + ("sleep 0.5; ./t" if ignored else "exec sleep 60")
        disposition = signal.SIG_IGN if ignored else signal.SIG_DFL
        proc = subprocess.Popen([TMTC, "analyze", "--no-config", "--dir", ".", "--format", "json", "-j", "1", *project(proj, test)],
                                cwd=proj, env=dict(ENV, TMPDIR=str(proj / "tmp")), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, start_new_session=True, preexec_fn=lambda: signal.signal(sig, disposition))
        try:
            pids = proj / "pids"
            end = time.monotonic() + 60
            while not (pids.exists() and pids.read_text().endswith("\n")):
                assert time.monotonic() < end and proc.poll() is None, (name, proc.poll())
                time.sleep(0.02)
            proc.send_signal(sig)
            out, err = proc.communicate(timeout=60)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        ctx = (name, ignored, proc.returncode, out[:400], err[-600:])
        assert proc.returncode == (0 if ignored else code), ctx
        assert json.loads(out)["evaluation"] == ("complete" if ignored else "interrupted"), ctx
        for pid in map(int, pids.read_text().split()):
            shown = subprocess.run(["ps", "-o", "args=", "-p", str(pid)], capture_output=True, text=True).stdout
            assert "sleep 60" not in shown, ("still running", pid, ctx)
        # No instrumented object or program for the next make to take as up to date, no TMPDIR left
        left = [p.name for p in (proj / "a.o", proj / "t") if p.exists()]
        assert not left and not list((proj / "tmp").glob("tmt.*")), (left, ctx)

    with ThreadPoolExecutor(3) as pool:
        for f in [pool.submit(one, *a) for a in (("SIGHUP", 129, False), ("SIGQUIT", 131, False), ("SIGHUP", 129, True))]:
            f.result()


def sigpipe(tmp):
    """Builds and tests get SIGPIPE as a shell gives it to them, not ignored as in tmtc."""
    (tmp / "check.c").write_text("#include <signal.h>\nint main(void) { return signal(SIGPIPE, SIG_DFL) == SIG_DFL ? 0 : 7; }\n")
    cc(tmp / "check", tmp / "check.c")
    args = project(tmp, "./check && ./t")
    args[args.index("make")] = "./check && make"
    r, rep = analyze(tmp, *args)
    assert r.returncode == 0 and rep["summary"]["killed"] == 4, (r.returncode, r.stdout[:600], r.stderr)


def nested(tmp):
    """The tests of one project run tmtc on another: a mutant of the first must not turn the second's probes off."""
    inner = tmp / "inner"
    inner.mkdir()
    project(inner)
    (tmp / "lib.c").write_text("int hot;\nint tool(int level);\nint tool(int level) { hot = level >= 3; return 0; }\n")
    (tmp / "t.c").write_text("int tool(int level);\nint main(void) { return tool(3); }\n")
    # The inner build keeps the outer variables (it may start a program the outer campaign tests: tmtc's
    # own compiler wrapper); no inner test sees one of them
    (inner / "build.sh").write_text('env | grep "^TMT_C_" | sort > now\ncmp -s now was && make\n')
    (inner / "test.sh").write_text('env | grep "^TMT_C_" | sort > now\ngrep -Fxf was now && exit 9\n./t\n')
    (tmp / "test.sh").write_text(
        "./t || exit 1\nd=$(mktemp -d) && cp inner/* \"$d\" && cd \"$d\" || exit 8\n"
        "env | grep '^TMT_C_' | sort > was\ntest -s was || exit 5\n"
        f"{shlex.quote(TMTC)} analyze --no-config --dir . --include a.c --build-cmd 'sh build.sh' --test-cmd 'sh test.sh'"
        " -j 1 --format text > o.txt 2>&1\ngrep -q '4 killed' o.txt || { cat o.txt >&2; exit 6; }\n")
    r, rep = analyze(tmp, "--include", "lib.c", *CMP_RULES, "--build-cmd", "$CC lib.c t.c -o t", "--test-cmd", "sh test.sh")
    assert r.returncode == 2 and counts(rep) == {"killed": 0, "survived": 2, "incomplete": 0}, \
        (r.returncode, r.stdout[:900], r.stderr)


def removal(tmp):
    """tmt_runner_rm_rf_safe removes what the user cannot write or list, and stops at a mount."""
    if MAC:
        # A mount needs a disk image attached to the user's own system here: the same check of the device
        # number is tested on Linux, in namespaces that vanish with the test
        print("[v024] SKIP removal: Linux only")
        return
    (tmp / "rm.c").write_text('#include "tmt_internal.h"\n'
                              'int main(int c, char **v) { return c == 2 && tmt_runner_rm_rf_safe(v[1]) ? 0 : 1; }\n')
    rm = tmp / "rm"
    cc(rm, "-D_GNU_SOURCE", *(x for d in ("generated", "runtime", "c") for x in ("-I", ROOT / "src" / d)), tmp / "rm.c",
       *(ROOT / "src" / f for f in ("c/runner.c", "c/proc_stop.c", "c/util.c", "runtime/tmt_c_rt_core.c", "generated/Custard.c")))

    def remove(path):
        return subprocess.run([str(rm), str(path)], timeout=60).returncode == 0

    outside = tmp / "outside"
    outside.mkdir()
    (outside / "keep").write_text("keep")

    def tree(name):
        top = tmp / name
        (top / "a/b").mkdir(parents=True)
        (top / "a/b/f").write_text("x")
        (top / "link").symlink_to(outside)
        return top

    top = tree("plain")
    for d, mode in (("sealed", 0o000), ("listed", 0o500)):
        (top / d / "in").mkdir(parents=True)
        (top / d / "in/f").write_text("x")
        (top / d / "in/f").chmod(0o400)
        (top / d).chmod(mode)
    assert remove(top) and not top.exists() and (outside / "keep").exists()
    (tmp / "to-link").symlink_to(outside)
    assert remove(tmp / "to-link") and not (tmp / "to-link").is_symlink() and (outside / "keep").exists()
    assert remove(tmp / "absent")

    ns = ["unshare", "--user", "--map-root-user", "--mount"]
    if not shutil.which("unshare") or subprocess.run([*ns, "true"], capture_output=True).returncode != 0:
        print("[v024] SKIP removal with a mount: no user and mount namespace here")
        return
    # A bind mount has the device number of the file system around it, a tmpfs one of its own
    for kind, mount in (("bind", 'mount --bind "$1" "$2"'), ("tmpfs", 'mount -t tmpfs none "$2" && echo keep > "$2/keep"')):
        top = tree(kind)
        mnt = top / "mnt"
        mnt.mkdir()
        script = (f'{mount} || exit 9; "$3" "$2" && exit 8; test -e "$2/keep" || exit 7; '
                  '"$3" "$4" && exit 6; test -e "$2/keep" || exit 5; exit 0')
        r = subprocess.run([*ns, "sh", "-c", script, "sh", str(outside), str(mnt), str(rm), str(top)], timeout=60)
        assert r.returncode == 0 and (outside / "keep").exists(), (kind, r)
        assert sorted(p.name for p in top.iterdir()) == ["mnt"], kind
        assert remove(top) and not top.exists(), kind


CASES = [doubles, handler_campaign, handler_runtime, handler_in_lock, network_none, stop_signals, sigpipe, nested, removal]


def main():
    only = sys.argv[2:]
    # Resolved, and short: the names of UNIX sockets have little room
    with tempfile.TemporaryDirectory(prefix="v24") as raw, ThreadPoolExecutor(4) as pool:
        base = Path(raw).resolve()

        def run(case):
            tmp = base / case.__name__
            tmp.mkdir()
            began = time.monotonic()
            case(tmp)
            print(f"[v024] {case.__name__} done ({time.monotonic() - began:.1f}s).", flush=True)

        jobs = [pool.submit(run, c) for c in CASES if not only or c.__name__ in only]
        failed = False
        for job in jobs:
            if job.exception():
                failed = True
                traceback.print_exception(None, job.exception(), job.exception().__traceback__)
        if failed:
            sys.exit(1)
    print("cli_runtime_runner_v024: ALL PASSED")


main()
