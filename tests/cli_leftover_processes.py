"""No process of a stopped command outlives the run: timeouts and signals."""
import csv
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

tmtc, scratch, table = sys.argv[1:]

# argv: pid file, kind, term. Each writes its pid. The last process of the chain loops, as a mutant that never ends does
LOOP = """import os, signal, subprocess, sys, time
pids, kind, term = sys.argv[1:]
def say(name):
    with open(name, "a") as f:
        print(os.getpid(), file=f)
if kind == "own_group":
    say(pids)
    subprocess.Popen([sys.executable, __file__, pids, "group", term], start_new_session=True).wait()
    sys.exit()
if kind.startswith("late"):  # told to stop, it starts one more: in a session of its own, or in the group
    def stop(*_):
        later = subprocess.Popen([sys.executable, __file__, pids, "group", term], start_new_session=kind == "late")
        with open(pids + ".later", "a") as f:
            print(later.pid, file=f)
        time.sleep(.3 if kind == "late" else 0)
        os._exit(0)
    signal.signal(signal.SIGTERM, stop)
elif term == "ignored":
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
else:
    def told(*_):
        say(pids + ".told")
        time.sleep(.15)
        say(pids + ".done")
        os._exit(0)
    signal.signal(signal.SIGTERM, told)
say(pids)  # only now: it can be told to stop
while True:
    time.sleep(.05)
"""


def alive(pid):
    out = subprocess.run(["ps", "-o", "stat=,command=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()
    return bool(out) and not out.startswith("Z") and "loop.py" in out


def inner_runs(root):
    """The tmtc that the test of another one runs: the shell that became it has noted its pid."""
    note = root.parent / (root.name + "-outer") / "inner"
    pid = note.read_text().strip() if note.exists() else None
    out = pid and subprocess.run(["ps", "-o", "stat=,command=", "-p", pid], capture_output=True, text=True).stdout.strip()
    return bool(out) and not out.startswith("Z") and " analyze " in out


def clean_up(run, root):
    """Whatever a failed check left: all that names its directory, which nothing else has."""
    run.kill()
    run.wait()
    for _ in range(3):
        for line in subprocess.run(["ps", "-axww", "-o", "pid=,command="], capture_output=True, text=True).stdout.splitlines():
            pid, _, command = line.strip().partition(" ")
            if f"{root}/" in command or f"{root}-outer" in command or f" {root} " in command + " ":
                try:
                    os.kill(int(pid), signal.SIGKILL)
                except ProcessLookupError:
                    pass
        time.sleep(.05)


def wait_for(what, seconds):
    deadline = time.time() + seconds
    while time.time() < deadline:
        if what():
            return True
        time.sleep(.05)
    return False


def check(root, row):
    root.mkdir()
    (root / "a.c").write_text("int hit(int x) { return x >= 6; }\n")
    (root / "main.c").write_text("int hit(int);\nint main(void) { return !hit(6) || hit(5); }\n")
    (root / "loop.py").write_text(LOOP)
    pids = root / "pids"
    loop = f"{sys.executable} loop.py {pids} {'own_group' if row['Child'] == 'nested' else row['Child']} {row['Term']}"
    build, test = "$CC main.c a.c -o app", "./app"
    if row["Command"] == "build":
        build += " && " + loop
    else:
        test = loop
    args = [tmtc, "analyze", "--no-config", "--dir", str(root), "--kill-grace", "2", "--build-cmd", build, "--test-cmd", test]
    if row["Stop"] == "timeout":
        args += ["--build-timeout", "8", "--baseline-timeout", "8"]
    args.append("a.c")
    if row["Child"] == "nested":  # a tmtc that another tmtc's test runs
        inner = " ".join(f"'{a}'" for a in args)
        outer = root.parent / (root.name + "-outer")
        outer.mkdir()
        (outer / "b.c").write_text("int main(void) { return 6 >= 7; }\n")
        args = [tmtc, "analyze", "--no-config", "--dir", str(outer), "--kill-grace", "2", "--build-cmd", "$CC b.c -o b",
                "--test-cmd", "echo $$ > inner; exec env -u CC " + inner.replace("--build-timeout' '8'", "--build-timeout' '0'")
                .replace("--baseline-timeout' '8'", "--baseline-timeout' '0'"), "--baseline-timeout",
                "15" if row["Stop"] == "timeout" else "0", "b.c"]
    run = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    want = 1 if row["Child"] in ("group", "late", "late_group") else 2

    def started(later=True):
        return [int(p) for f in [pids] + [Path(f"{pids}.later")] * later if f.exists() for p in f.read_text().split()]

    try:
        assert wait_for(lambda: pids.exists() and len(pids.read_text().split()) >= want, 60), row
        assert row["Child"] != "nested" or inner_runs(root), row
        if row["Stop"] != "timeout":
            run.send_signal(signal.SIGINT)
        _, err = run.communicate(timeout=90)
        assert run.returncode == (130 if row["Stop"] == "interrupt" else 1), (row, run.returncode, err[-800:])
        assert wait_for(lambda: not any(alive(p) for p in started()), 20), (row, started(), err[-800:])
        assert wait_for(lambda: not inner_runs(root), 10), row
        # One that a stopped command started last may have been about to write its pid
        time.sleep(.3)
        assert not any(alive(p) for p in started()), (row, started())
        # SIGTERM comes once, and there is time to clean up. A late one may get it before it can handle it
        told, done = ((root / f"pids.{n}").read_text().split() if (root / f"pids.{n}").exists() else [] for n in ("told", "done"))
        assert len(told) == len(set(told)) and set(done) == set(told), (row, told, done)
        if row["Term"] == "obeyed" and not row["Child"].startswith("late"):
            assert told == [str(started()[-1])], (row, told, started())
        assert row["Child"] not in ("late", "late_group") or Path(f"{pids}.later").exists() or row["Term"] == "ignored", row
    finally:
        clean_up(run, root)


def check_left_running(root, stop):
    """A program that a command which ended by itself left running is the project's own, however tmtc ends."""
    root.mkdir()
    (root / "a.c").write_text("int main(void) { return 6 >= 7; }\n")
    (root / "loop.py").write_text(LOOP)
    pids, testing = root / "pids", root / "testing"
    build = (f"$CC a.c -o app && {{ [ -f {pids} ] || {sys.executable} loop.py {pids} group obeyed > /dev/null 2>&1 & }} && "
             f"while [ ! -s {pids} ]; do sleep .05; done")
    test = "./app" if stop is None else f"touch {testing}; sleep 30"
    run = subprocess.Popen([tmtc, "analyze", "--no-config", "--dir", str(root), "--build-cmd", build, "--test-cmd", test, "a.c"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        if stop is not None:
            assert wait_for(testing.exists, 60)
            run.send_signal(stop)
        run.wait(timeout=90)
        assert alive(int(pids.read_text().split()[0])), stop
    finally:
        clean_up(run, root)


# Told to stop, it starts others without end, each in a session of its own. Limited, should the stop fail
SPREAD = """import os, signal, sys, time
def spread(*_):
    for _ in range(3):  # four of them, not in one group: they cannot be killed at once
        if os.fork() == 0:
            os.setsid()
            break
    for _ in range(100):
        if os.fork() == 0:
            os.setsid()
            time.sleep(20)
            os._exit(0)
        time.sleep(.0005)
    open(sys.argv[1] + ".all", "w").close()
    time.sleep(20)
signal.signal(signal.SIGTERM, spread)
open(sys.argv[1], "w").close()
time.sleep(60)
"""


def check_spreading(root):
    """What starts others until it is killed is stopped before it is killed: none is started unseen."""
    root.mkdir()
    (root / "a.c").write_text("int main(void) { return 6 >= 7; }\n")
    (root / "loop.py").write_text(SPREAD)
    ready = root / "ready"
    run = subprocess.Popen([tmtc, "analyze", "--no-config", "--dir", str(root), "--kill-grace", "0.05", "--build-cmd", "$CC a.c -o app",
                            "--test-cmd", f"exec {sys.executable} {root}/loop.py {ready}", "a.c"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def left():
        out = subprocess.run(["ps", "-axww", "-o", "pid=,stat=,command="], capture_output=True, text=True).stdout
        rows = [line.split(None, 2) for line in out.splitlines()]
        return [r[0] for r in rows if len(r) == 3 and f"{root}/loop.py" in r[2] and not r[1].startswith("Z") and int(r[0]) != run.pid]

    try:
        assert wait_for(ready.exists, 60)
        run.send_signal(signal.SIGINT)
        run.wait(timeout=90)
        assert wait_for(lambda: not left(), 5), f"{len(left())} left"
    finally:
        clean_up(run, root)


base = Path(scratch).resolve()
base.mkdir(parents=True, exist_ok=True)
with open(table) as cases:
    rows = list(csv.DictReader(cases, delimiter="\t"))
failed = []
for i, row in enumerate(rows):
    try:
        check(base / str(i), row)
    except AssertionError as error:
        failed.append(error)
assert not failed, "\n".join(str(f)[:700] for f in failed)
for name, stop in ("ends", None), ("interrupt", signal.SIGINT):
    check_left_running(base / f"left-running-{name}", stop)
check_spreading(base / "spreading")
print(f"[cli] No process of a stopped command is left ({len(rows)} cases).")
