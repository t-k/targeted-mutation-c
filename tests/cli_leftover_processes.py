"""No process of a stopped command outlives the run: timeouts, signals, and tmtc itself killed."""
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
        subprocess.Popen([sys.executable, __file__, pids, "group", term], start_new_session=kind == "late")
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


def commands(root):
    out = subprocess.run(["ps", "-axww", "-o", "command="], capture_output=True, text=True).stdout
    return [line for line in out.splitlines() if f"{root}/" in line + "/" and " analyze " in line and "ps -axww" not in line
            and f" {root} " in line]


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
                "--test-cmd", "env -u CC " + inner.replace("--build-timeout' '8'", "--build-timeout' '0'")
                .replace("--baseline-timeout' '8'", "--baseline-timeout' '0'"), "--baseline-timeout",
                "15" if row["Stop"] == "timeout" else "0", "b.c"]
    run = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    want = 1 if row["Child"] in ("group", "late", "late_group") else 2

    def started():
        return [int(p) for p in pids.read_text().split()] if pids.exists() else []

    try:
        assert wait_for(lambda: pids.exists() and len(pids.read_text().split()) >= want, 60), row
        if row["Stop"] != "timeout":
            run.send_signal(signal.SIGKILL if row["Stop"] == "killed" else signal.SIGINT)
        if row["Stop"] == "both":  # killed while it stops them: the guard goes on from there
            sure = row["Child"] == "group" and row["Term"] == "obeyed"
            assert wait_for((root / "pids.told").exists, 20 if sure else .3) or not sure, row
            run.send_signal(signal.SIGKILL)
        _, err = run.communicate(timeout=90)
        # a tmtc that was killed cannot wait for them itself
        assert wait_for(lambda: not any(alive(p) for p in started()), 20), (row, started(), err[-800:])
        # nor a guard, whose command line is that of its tmtc
        assert wait_for(lambda: not commands(root), 10), (row, commands(root))
        # One that a stopped command started last may have been about to write its pid
        time.sleep(.3)
        assert not any(alive(p) for p in started()), (row, started())
        # SIGTERM comes once, and there is time to clean up. A late one may get it before it can handle it
        told, done = ((root / f"pids.{n}").read_text().split() if (root / f"pids.{n}").exists() else [] for n in ("told", "done"))
        assert len(told) == len(set(told)) and set(done) == set(told), (row, told, done)
        if row["Term"] == "obeyed" and not row["Child"].startswith("late"):
            assert told == [str(started()[-1])], (row, told, started())
    finally:
        run.kill()
        for pid in started():
            if alive(pid):
                os.kill(pid, signal.SIGKILL)


def has_guard(root):
    """Whether commands run with one: not in most containers, where limits on processes may be out of sight."""
    root.mkdir()
    (root / "a.c").write_text("int main(void) { return 6 >= 7; }\n")
    run = subprocess.Popen([tmtc, "analyze", "--no-config", "--dir", str(root), "--build-cmd", "$CC a.c -o app",
                            "--test-cmd", f"touch {root}/testing; sleep 30", "a.c"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    assert wait_for((root / "testing").exists, 60)
    count = len(commands(root))
    run.send_signal(signal.SIGINT)
    run.wait(timeout=60)
    return count > 1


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
    if stop is not None:
        assert wait_for(testing.exists, 60)
        run.send_signal(stop)
    run.wait(timeout=90)
    assert wait_for(lambda: not commands(root), 10), commands(root)
    pid = int(pids.read_text().split()[0])
    assert alive(pid), stop
    os.kill(pid, signal.SIGKILL)


base = Path(scratch).resolve()
base.mkdir(parents=True, exist_ok=True)
with open(table) as cases:
    rows = list(csv.DictReader(cases, delimiter="\t"))
if not has_guard(base / "guard"):
    assert sys.platform != "darwin" and not os.environ.get("GITHUB_ACTIONS")
    rows = [row for row in rows if row["Stop"] not in ("killed", "both")]
    print("[cli] No guard here: tmtc being killed is not tested.")
failed = []
for i, row in enumerate(rows):
    try:
        check(base / str(i), row)
    except AssertionError as error:
        failed.append(error)
assert not failed, "\n".join(str(f)[:700] for f in failed)
for name, stop in ("ends", None), ("interrupt", signal.SIGINT), ("killed", signal.SIGKILL):
    check_left_running(base / f"left-running-{name}", stop)
print(f"[cli] No process of a stopped command is left ({len(rows)} cases).")
