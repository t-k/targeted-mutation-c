"""Exercise confirmation against a deterministic stand-in for a sanitizer test suite."""
import csv
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def check(binary, result, slots, progress):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "project"
        root.mkdir()
        (root / "f.c").write_text("int f(int x) { return x < 3; }\nint g(int y) { return y < 4; }\n")
        # The ledger lives outside the project, shared by independent build copies.
        detect = f"""log={shlex.quote(tmp)}/log
if grep -q 'x *<=' f.c; then id=x
elif grep -q 'y *<=' f.c; then id=y
else exit 0; fi
"""
        build = "true"
        if result == "build":
            build = detect + 'echo "build $id" >>"$log"; echo "error: invalid build" >&2; exit 1'
        if result == "timeout" and progress != "on":
            build = detect + 'echo "build $id" >>"$log"; sleep 10'
        # Allow a delayed first progress tick on loaded macOS runners.
        delay = 0.6 if progress == "on" else 0.15
        test = detect + f"""
attempt=first
if grep -q "end $id first" "$log" 2>/dev/null; then attempt=retry; fi
echo "start $id $attempt" >>"$log"
sleep {delay}
echo "end $id $attempt" >>"$log"
case {result}-$attempt in
    timeout-*) sleep 10;;
    exec-*|retry_error-retry) exit 127;;
    pass-*|flaky-retry) exit 0;;
    *) printf '%1010sfailed %s %s' x "$id" "$attempt" >&2; exit 1;;
esac
"""
        args = [binary, "analyze", "--dir", str(root), "--source-only", "--no-config", "--jobs", "2",
                "--format", "json", "--build-cmd", "true", "--test-cmd", "true",
                "--sanitizer-build-cmd", build, "--sanitizer-test-cmd", test,
                "--sanitizer-scope", "all", "--progress",
                "--rule", "comparison-boundary", "f.c"]
        if slots == "single":
            args.extend(["--sanitizer-jobs", "1"])
        if progress == "quiet":
            args.append("--quiet")
        if result == "timeout":
            args.append("--timeout-as-killed")
            if progress != "on":
                args.extend(["--build-timeout", "1"])
        env = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="0" if progress == "off" else "0.05")
        proc = subprocess.run(args, env=env, capture_output=True, text=True, timeout=45)
        assert proc.returncode == (0 if result == "repeat" else 2), (result, proc)
        r = json.loads(proc.stdout)
        s = r["summary"]
        events = (Path(tmp) / "log").read_text().splitlines()
        retry = result in ("flaky", "repeat", "retry_error")
        if build == "true":
            seen, active = set(), set()
            for event in events:
                action, name, attempt = event.split()
                key = (name, attempt)
                if action == "start":
                    assert key not in seen, events
                    if attempt == "retry":
                        assert len(seen) >= 2 and not active, events
                    if slots == "single":
                        assert not active, events
                    seen.add(key)
                    active.add(key)
                else:
                    active.remove(key)
            assert not active and len(seen) == (4 if retry else 2), events
        assert s["sanitizer_replays"] == 2 and s["sanitizer_kills"] == (2 if result == "repeat" else 0), r
        assert s["sanitizer_inconclusive"] == (0 if result in ("repeat", "pass") else 2), r
        for m in r["findings"]:
            if result == "repeat":
                assert m["evidence"] == "sanitizer" and m["verdict"] == "killed", m
                assert f"failed {m['original'][0]} retry" in m["sanitizer_detail"], m
            else:
                assert m["verdict"] == "source-survivor", m
                if result == "pass":
                    assert m["sanitizer"] == "survived", m
                else:
                    why = {"flaky": "flaky", "timeout": "time limit", "exec": "failed to execute",
                           "retry_error": "failed to execute", "build": "did not compile"}[result]
                    assert m["sanitizer"] == "inconclusive" and why in m["sanitizer_detail"], m
        if result == "exec" and slots == "inherited":
            args[args.index("json")] = "text"
            text = subprocess.run(args, env=env, capture_output=True, text=True, timeout=45)
            assert text.returncode == 2, text
            for m in r["findings"]:
                line = text.stdout.split(f"[{m['id']}]", 1)[1].split("source-survivor", 1)[0]
                assert f"sanitizer: {m['sanitizer_detail']}" in line, text
        lines = [line for line in proc.stderr.splitlines() if "sanitizer-progress" in line]
        if progress != "on":
            assert not lines, lines
        elif result != "build":
            assert any("0/2" in line and "running=" in line and "elapsed=" in line for line in lines), lines
            assert "2/2" in lines[-1] and f"killed={s['sanitizer_kills']}" in lines[-1], lines
            assert f"inconclusive={s['sanitizer_inconclusive']}" in lines[-1], lines


with open(Path(__file__).resolve().parents[1] / "verification/pict/san_confirm.tsv", newline="") as matrix:
    rows = list(csv.reader(matrix, delimiter="\t"))[1:]
assert rows
for row in rows:
    check(sys.argv[1], *row)
print(f"[cli] Sanitizer confirmation ({len(rows)} cases)")
