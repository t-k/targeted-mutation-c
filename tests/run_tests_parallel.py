#!/usr/bin/env python3
"""Runs the end-to-end test suites side by side.

Usage: run_tests_parallel.py <build dir> [suite...]

Every suite is a process of its own with its own TMPDIR and log (<build dir>/test-logs/<suite>.log).
TEST_JOBS sets how many run at a time (default: the number of processors); TEST_JOBS=1 runs the same
commands one after the other. The first failure stops the others, prints its log and exits 1.
"""
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
STOP_GRACE_SEC = 10
REMAINING_JOBS = 6  # cli_remaining takes minutes on its own: its sections are dealt out to this many jobs
# Sections of cli_remaining that build under a limit of one second. They run last with nothing beside
# them: other suites on the same processors make the build that has to fit in the limit miss it.
TIMED_TAGS = ("D17", "D20")
TIMED_SUITE = "cli_remaining-timed"
TIMED_SUITES = {TIMED_SUITE, "test_cli-progress"}

# tests/<name>.py and its arguments after the tmtc binary: {tmp} is a fresh directory, {pict} is
# verification/pict. The slowest come first, so that none of them is left to run alone at the end.
PYTHON_SUITES = [
    ("cli_sanitizer_replay", "{tmp} {pict}/sanitizer_replay.tsv"),
    ("cli_remaining", "{tmp} {pict}"),
    ("cli_build_copy_merge", "{tmp} {pict}/build_copy_merge.tsv"),
    ("cli_restore_outputs", "{tmp} {pict}/restore_outputs.tsv"),
    ("cli_leftover_processes", "{tmp} {pict}/leftover_processes.tsv"),
    ("cli_context_reuse", "{tmp} {pict}/context_reuse.tsv"),
    ("cli_proof_mode", ""),
    ("cli_clone_exclude", "{tmp} {pict}/clone_exclude.tsv"),
    ("cli_clone_include", "{tmp} {pict}/clone_include.tsv"),
    ("cli_sanitizer_scope_progress", "{tmp} {pict}/sanitizer_scope_progress.tsv"),
    ("cli_full_rules", "{tmp} {pict}/full_rules.tsv"),
    ("cli_broad_targeted", "{tmp} {pict}/broad_targeted.tsv"),
    ("cli_replay_options", ""),
    ("cli_san_cases", ""),
    ("cli_candidates_from", "{pict}/candidates_from.tsv"),
    ("cli_tmpdir", "{tmp} {pict}/tmpdir.tsv"),
    ("cli_setup", ""),
    ("cli_baseline_failure", ""),
    ("cli_header_build_context", "{tmp} {pict}/header_build_context.tsv"),
    ("cli_probe_limits", ""),
    ("cli_release_regressions", ""),
    ("cli_tmt_ignore", "{tmp} {pict}/tmt_ignore.tsv"),
    ("cli_limits", "{tmp}"),
    ("cli_audit_hardening", ""),
    ("cli_scan_v024", ""),
    ("cli_config_report_v024", ""),
    ("cli_runtime_runner_v024", ""),
    ("cli_campaign_v024", ""),
    ("cli_zero_site_diagnostics", "{tmp} {pict}/zero_site_diagnostics.tsv"),
    ("cli_cc_parse_flags", "{tmp} {pict}/cc_parse_flags.tsv"),
    ("cli_header_unit", "{tmp} {pict}/header_unit.tsv"),
    ("cli_long_option_equals", "{tmp} src/c/config.c {pict}/long_option_equals.tsv"),
    ("cli_gates", ""),
    ("cli_fail_on_gaps_toml", "{pict}"),
    ("cli_sanitizer_baseline_log", "{pict}"),
    ("cli_gate_flags", "{pict}"),
    ("cli_source_context", "{tmp} {pict}/source_context.tsv"),
    ("cli_sanitizer_timeouts", "{tmp} {pict}/sanitizer_timeouts.tsv"),
    ("cli_source_margin", ""),
    ("cli_review", ""),
    ("cli_proof", ""),
    ("cli_replay_eta", "{pict}/replay_eta.tsv"),
    ("cli_lines_direct", "{pict}/lines_direct.tsv"),
    ("cli_selection_reuse", "{tmp} {pict}/selection_reuse.tsv"),
    ("cli_header_baseline_trace", "{tmp} {pict}/header_baseline_trace.tsv"),
    ("cli_source_replay_make", "{tmp}"),
    ("cli_instrumented_feature_macros", "{tmp}"),
    ("cli_scan_cases", ""),
    ("cli_selector_cases", ""),
    ("cli_bounds", ""),
    ("cli_builtin_headers", ""),
    ("cli_replay_env", ""),
    ("cli_report_only", ""),
    ("cli_cxx", ""),
    ("readme_options", "README.md src/c/config.c"),
]


def remaining_tags():
    """The tags of the sections of cli_remaining.py, from the table at its end."""
    text = (ROOT / "tests/cli_remaining.py").read_text(encoding="utf-8")
    tags = re.findall(r'\("(D[0-9/D]+)", section_\w+\)', text)
    if not tags or len(tags) != len(re.findall(r"^def section_", text, re.M)):
        sys.exit("run_tests_parallel: cannot read the section table of tests/cli_remaining.py")
    return tags


def suites(build: str):
    """(name, command, variables) of every suite; {tmp} is still to be filled in."""
    tmtc = str(ROOT / build / "tmtc")
    found = {p.stem for p in (ROOT / "tests").glob("cli_*.py")} | {"readme_options"}
    listed = [name for name, _ in PYTHON_SUITES]
    if found != set(listed) or len(listed) != len(set(listed)):
        sys.exit(f"run_tests_parallel: PYTHON_SUITES and tests/ differ: {sorted(found ^ set(listed))}")
    sections = subprocess.run(["sh", "tests/test_cli.sh", "--list"], cwd=ROOT, check=True,
                              capture_output=True, text=True).stdout.split()
    if not sections:
        sys.exit("run_tests_parallel: tests/test_cli.sh lists no sections")
    python, timed = [], []
    for name, args in PYTHON_SUITES:
        cmd = [sys.executable, f"tests/{name}.py", tmtc] + args.split()
        if name == "cli_remaining" and "S26_ONLY" not in os.environ:
            tags = remaining_tags()
            if not set(TIMED_TAGS) <= set(tags):
                sys.exit("run_tests_parallel: TIMED_TAGS names a section cli_remaining.py does not have")
            timed = [(TIMED_SUITE, cmd, {"S26_ONLY": ",".join(TIMED_TAGS)})]
            tags = [tag for tag in tags if tag not in TIMED_TAGS]
            for k in range(REMAINING_JOBS):
                python.append((f"{name}-{k + 1}", cmd, {"S26_ONLY": ",".join(tags[k::REMAINING_JOBS])}))
        else:
            python.append((name, cmd, {}))
    shell = []
    for s in sections:
        item = (f"test_cli-{s}", ["sh", "tests/test_cli.sh", s], {})
        if item[0] in TIMED_SUITES:
            timed.append(item)
        else:
            shell.append(item)
    shell.append(("test_semantics", ["sh", "tests/test_semantics.sh"], {}))
    # The first Python suites are the slowest, the shell sections come next
    return python[:12] + shell + python[12:] + timed


def start(name, cmd, variables, build, scratch, logs):
    tmpdir = Path(tempfile.mkdtemp(prefix="t", dir=scratch))
    work = tmpdir / "w"
    work.mkdir()
    # Absolute paths for what the suites read, as some of them change directory
    fill = {"{tmp}": str(work), "{pict}": str(ROOT / "verification/pict")}
    argv = []
    for word in cmd:
        for key, value in fill.items():
            word = word.replace(key, value)
        argv.append(word)
    env = dict(os.environ, TMPDIR=str(tmpdir), TMT_BUILD_DIR=build, **variables)
    # Variables given to make (CC=...) must not reach the makes the fixtures run
    for key in ("MAKEFLAGS", "MFLAGS", "GNUMAKEFLAGS", "MAKELEVEL", "MAKEOVERRIDES"):
        env.pop(key, None)
    log = logs / f"{name}.log"
    with open(log, "wb") as out:
        # A process group each, so that a suite is stopped with everything it started
        proc = subprocess.Popen(argv, cwd=ROOT, env=env, stdin=subprocess.DEVNULL, stdout=out,
                                stderr=subprocess.STDOUT, start_new_session=True)
    return {"name": name, "proc": proc, "log": log, "tmpdir": tmpdir, "began": time.monotonic()}


def signal_group(job, sig):
    try:
        os.killpg(job["proc"].pid, sig)
    except ProcessLookupError:
        pass


def stop(jobs):
    """SIGTERM first: tmtc and the suites then clean up after themselves."""
    for job in jobs:
        signal_group(job, signal.SIGTERM)
    deadline = time.monotonic() + STOP_GRACE_SEC
    for job in jobs:
        try:
            job["proc"].wait(max(0.0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            signal_group(job, signal.SIGKILL)
            job["proc"].wait()


def interrupted(signum, _frame):
    raise KeyboardInterrupt(signum)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    build = os.path.relpath(sys.argv[1], ROOT)
    todo = suites(build)
    if sys.argv[2:]:
        unknown = set(sys.argv[2:]) - {name for name, _, _ in todo}
        if unknown:
            sys.exit(f"run_tests_parallel: no such suite: {' '.join(sorted(unknown))}")
        todo = [suite for suite in todo if suite[0] in sys.argv[2:]]
    try:
        limit = int(os.environ.get("TEST_JOBS") or os.cpu_count() or 4)
    except ValueError:
        limit = 0
    if limit < 1:
        sys.exit("run_tests_parallel: TEST_JOBS must be a positive number")
    logs = ROOT / build / "test-logs"
    logs.mkdir(parents=True, exist_ok=True)
    signal.signal(signal.SIGTERM, interrupted)
    signal.signal(signal.SIGHUP, interrupted)

    total, began, work_sec = len(todo), time.monotonic(), 0.0
    running, done, failed = [], 0, []
    scratch = Path(tempfile.mkdtemp(prefix="tmt-"))
    print(f"[tests] {total} suites, {limit} at a time, logs in {os.path.relpath(logs)}", flush=True)
    try:
        while (todo or running) and not failed:
            while todo:
                next_timed = todo[0][0] in TIMED_SUITES
                running_timed = any(j["name"] in TIMED_SUITES for j in running)
                if running_timed:
                    break
                if next_timed and running:
                    break
                if len(running) >= limit:
                    break
                running.append(start(*todo.pop(0), build, scratch, logs))
            time.sleep(0.05)
            for job in [j for j in running if j["proc"].poll() is not None]:
                running.remove(job)
                sec = time.monotonic() - job["began"]
                work_sec += sec
                done += 1
                ok = job["proc"].returncode == 0
                skips = [ln for ln in job["log"].read_text(errors="replace").splitlines() if "SKIP" in ln]
                print(f"[tests] {'PASS' if ok else 'FAIL'} {job['name']} ({sec:.1f}s) [{done}/{total}]", flush=True)
                for line in skips:
                    print(f"[tests]      {line}", flush=True)
                if ok:
                    shutil.rmtree(job["tmpdir"], ignore_errors=True)
                else:
                    failed.append(job)
    except KeyboardInterrupt:
        print("[tests] interrupted", file=sys.stderr, flush=True)
        stop(running)
        return 130
    finally:
        stop(running)
        shutil.rmtree(scratch, ignore_errors=True)
    if failed:
        for job in failed:
            print(f"\n[tests] ---- {job['name']} exited {job['proc'].returncode}: {job['log']} ----", flush=True)
            print(job["log"].read_text(errors="replace"), flush=True)
        names = " ".join(job["name"] for job in failed)
        print(f"[tests] FAILED: {names}; {len(running) + len(todo)} other suites stopped or not started", flush=True)
        return 1
    print(f"[tests] ALL {total} PASSED in {time.monotonic() - began:.1f}s ({work_sec:.0f}s of suites)", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
