#!/usr/bin/env python3
"""PICT matrix for --sanitizer-scope, periodic sanitizer progress without --progress, and summaries."""
import csv
import json
import os
from pathlib import Path
import re
import subprocess
import sys


def main():
    binary, scratch, matrix = sys.argv[1:]
    with open(matrix, newline="") as f:
        rows = list(csv.DictReader(f, delimiter="\t"))
    assert rows, "empty PICT matrix"

    sources = {
        "mixed": (
            "int a(int len) { return len < 4; }\n"
            "int b(int len) { return len < 8; }\n"
            "int c(int month) { return month == 4; }\n"
        ),
        "oob_only": (
            "int a(int len) { return len < 4; }\n"
            "int b(int len) { return len < 8; }\n"
        ),
        "non_oob_only": (
            "int c(int month) { return month == 4; }\n"
            "int d(int ch) { return ch < 0; }\n"
        ),
    }

    for idx, row in enumerate(rows):
        scope_mode = row["Scope"]
        survivors_kind = row["Survivors"]
        progress_mode = row["ProgressMode"]
        fmt = row["Format"]

        root = Path(scratch) / f"row{idx}"
        root.mkdir(parents=True, exist_ok=True)
        (root / "f.c").write_text(sources[survivors_kind])

        effective_scope = "all" if scope_mode in ("all_cli", "all_toml", "cli_overrides_toml") else "oob-suspect"
        expected_candidates = {"mixed": 5, "oob_only": 2, "non_oob_only": 3}[survivors_kind]
        expected_oob = {"mixed": 2, "oob_only": 2, "non_oob_only": 0}[survivors_kind]
        expected_replays = expected_candidates if effective_scope == "all" else expected_oob
        expected_skipped = expected_candidates - expected_replays

        # When nothing can be re-run (non_oob_only + oob-suspect), sanitizer_build_cmd must not even run.
        san_build = "false" if expected_replays == 0 else "true"
        san_test = "sleep 0.12" if progress_mode in ("quiet", "disabled") else "sleep 0.55"

        toml_lines = []
        if scope_mode == "oob_suspect_toml":
            toml_lines.append('sanitizer_scope = "oob-suspect"')
        elif scope_mode == "all_toml":
            toml_lines.append('sanitizer_scope = "all"')
        elif scope_mode == "cli_overrides_toml":
            toml_lines.append('sanitizer_scope = "oob-suspect"')
        if toml_lines:
            (root / "tmt.toml").write_text("\n".join(toml_lines) + "\n")

        rules = ["--rule", "comparison-boundary"]
        if survivors_kind != "oob_only":
            rules += ["--rule", "comparison-negation"]
        args = [
            binary, "analyze", "--dir", str(root), "--source-only", "--format", fmt,
            "--jobs", "1", "--build-cmd", "true", "--test-cmd", "true",
            "--sanitizer-build-cmd", san_build, "--sanitizer-test-cmd", san_test,
        ] + rules
        if not toml_lines:
            args.append("--no-config")
        if scope_mode == "oob_suspect_cli":
            args += ["--sanitizer-scope", "oob-suspect"]
        elif scope_mode in ("all_cli", "cli_overrides_toml"):
            args += ["--sanitizer-scope=all"]
        if progress_mode == "explicit":
            args.append("--progress")
        elif progress_mode == "quiet":
            args.append("--quiet")
        args.append("f.c")

        env = dict(os.environ)
        if progress_mode == "disabled":
            env["TMT_PROGRESS_INTERVAL_SEC"] = "0"
        else:
            env["TMT_PROGRESS_INTERVAL_SEC"] = "0.05"

        proc = subprocess.run(args, env=env, capture_output=True, text=True, timeout=60)
        ctx = f"row {idx} {row}: rc={proc.returncode} stderr={proc.stderr!r} stdout={proc.stdout[:1200]!r}"
        assert proc.returncode == 2, ctx

        # Verify stderr summary line
        if progress_mode == "quiet":
            assert "[tmtc] sanitizer replays:" not in proc.stderr, ctx
        else:
            m = re.search(
                r"^\[tmtc\] sanitizer replays: ([0-9.]+)s, (\d+) killed / (\d+) re-run "
                r"\((\d+) out-of-bounds suspect / (\d+) survivors, scope=(oob-suspect|all)\)$",
                proc.stderr, re.MULTILINE)
            assert m, ctx
            assert int(m[2]) == 0, ctx
            assert int(m[3]) == expected_replays, ctx
            assert int(m[4]) == expected_oob, ctx
            assert int(m[5]) == expected_candidates, ctx
            assert m[6] == effective_scope, ctx

        # Verify periodic sanitizer-progress lines (works even without --progress!)
        plines = [ln for ln in proc.stderr.splitlines() if "[tmtc] sanitizer-progress " in ln]
        if progress_mode in ("quiet", "disabled") or expected_replays == 0:
            assert not plines, (ctx, plines)
        else:
            assert plines, (ctx, "expected sanitizer-progress lines even without --progress")
            assert any(f"/{expected_replays} " in ln and "elapsed=" in ln for ln in plines), (ctx, plines)
            assert f"{expected_replays}/{expected_replays} " in plines[-1], (ctx, plines)
            if expected_replays >= 2:
                assert any("ETA ~" in ln for ln in plines), (ctx, plines)

        # Verify format-specific summary breakdown
        if fmt == "json":
            rep = json.loads(proc.stdout)
            s = rep["summary"]
            assert s["sanitizer_scope"] == effective_scope, (ctx, s)
            assert s["sanitizer_candidates"] == expected_candidates, (ctx, s)
            assert s["sanitizer_oob_suspects"] == expected_oob, (ctx, s)
            assert s["sanitizer_replays"] == expected_replays, (ctx, s)
            assert s["sanitizer_skipped"] == expected_skipped, (ctx, s)
            skipped = [fd for fd in rep["findings"] if fd.get("sanitizer") == "skipped"]
            assert len(skipped) == expected_skipped, (ctx, skipped)
            for fd in skipped:
                assert "not an out-of-bounds suspect" in fd.get("sanitizer_skip_reason", ""), (ctx, fd)
        elif fmt == "text":
            want = (
                f"sanitizer build (scope={effective_scope}): {expected_candidates} survivors "
                f"({expected_oob} out-of-bounds suspect), {expected_replays} re-run, 0 killed there, "
                f"0 not judged, {expected_skipped} not re-run"
            )
            assert want in proc.stdout, (ctx, want)
        elif fmt == "markdown":
            want = (
                f"| Sanitizer replays (scope={effective_scope}) | {expected_replays} re-run, "
                f"0 killed, 0 not judged, {expected_skipped} skipped "
                f"({expected_oob} out-of-bounds suspect / {expected_candidates} survivors,"
            )
            assert want in proc.stdout, (ctx, want)

    # Invalid scope values (CLI and tmt.toml) fail with exit 1
    bad_cli = subprocess.run(
        [binary, "list", "--no-config", "--sanitizer-scope", "bogus"],
        capture_output=True, text=True, timeout=10)
    assert bad_cli.returncode == 1 and "oob-suspect" in bad_cli.stderr and "all" in bad_cli.stderr, bad_cli

    bad_toml_dir = Path(scratch) / "bad_toml"
    bad_toml_dir.mkdir(parents=True, exist_ok=True)
    (bad_toml_dir / "f.c").write_text("int f(int len) { return len < 4; }\n")
    (bad_toml_dir / "tmt.toml").write_text('sanitizer_scope = "invalid"\n')
    bad_toml = subprocess.run(
        [binary, "list", "--dir", str(bad_toml_dir), "f.c"],
        capture_output=True, text=True, timeout=10)
    assert bad_toml.returncode == 1 and "sanitizer_scope" in bad_toml.stderr, bad_toml

    # Checkpoint rejects a mismatched --sanitizer-scope
    ck_dir = Path(scratch) / "ckpt_scope"
    ck_dir.mkdir(parents=True, exist_ok=True)
    (ck_dir / "f.c").write_text(sources["mixed"])
    ck_file = ck_dir / "ck.jsonl"
    base = [
        binary, "analyze", "--dir", str(ck_dir), "--source-only", "--no-config", "--quiet",
        "--format", "json", "--build-cmd", "true", "--test-cmd", "true",
        "--sanitizer-build-cmd", "true", "--sanitizer-test-cmd", "true",
        "--rule", "comparison-boundary", "--checkpoint", str(ck_file),
    ]
    r1 = subprocess.run(base + ["--sanitizer-scope", "oob-suspect", "f.c"], capture_output=True, text=True, timeout=30)
    assert r1.returncode == 2, r1
    r2 = subprocess.run(base + ["--sanitizer-scope", "all", "f.c"], capture_output=True, text=True, timeout=30)
    assert r2.returncode == 1 and "checkpoint" in (r2.stdout + r2.stderr).lower(), r2

    # Checkpoint resume and --report-only preserve prior sanitizer kills cleanly in JSON, text and Markdown
    ck_kill_dir = Path(scratch) / "ckpt_prior"
    ck_kill_dir.mkdir(parents=True, exist_ok=True)
    (ck_kill_dir / "f.c").write_text("int a(int len) { return len < 4; }\n")
    ck_kill_file = ck_kill_dir / "ck.jsonl"
    kill_test = "if grep -q 'len <=' f.c; then exit 1; fi; exit 0"
    ck_kill_base = [
        binary, "analyze", "--dir", str(ck_kill_dir), "--source-only", "--no-config", "--quiet",
        "--build-cmd", "true", "--test-cmd", "true",
        "--sanitizer-build-cmd", "true", "--sanitizer-test-cmd", kill_test,
        "--rule", "comparison-boundary", "--checkpoint", str(ck_kill_file),
    ]
    rk1 = subprocess.run(ck_kill_base + ["--format", "json", "f.c"], capture_output=True, text=True, timeout=30)
    assert rk1.returncode == 0, rk1
    s1 = json.loads(rk1.stdout)["summary"]
    assert s1["sanitizer_kills"] == 1 and s1["sanitizer_prior_kills"] == 0, s1

    rk2_json = subprocess.run(ck_kill_base + ["--format", "json", "f.c"], capture_output=True, text=True, timeout=30)
    assert rk2_json.returncode == 0, rk2_json
    s2 = json.loads(rk2_json.stdout)["summary"]
    assert s2["sanitizer_kills"] == 0 and s2["sanitizer_prior_kills"] == 1, s2

    rk2_text = subprocess.run(ck_kill_base + ["--format", "text", "f.c"], capture_output=True, text=True, timeout=30)
    assert rk2_text.returncode == 0 and "1 prior sanitizer kills from checkpoint" in rk2_text.stdout, rk2_text

    rk_ro_text = subprocess.run(ck_kill_base + ["--format", "text", "--report-only", "f.c"],
                                capture_output=True, text=True, timeout=30)
    assert rk_ro_text.returncode == 0 and "not run (--report-only; 1 prior sanitizer kills from checkpoint)" in rk_ro_text.stdout, rk_ro_text

    rk_ro_md = subprocess.run(ck_kill_base + ["--format", "markdown", "--report-only", "f.c"],
                              capture_output=True, text=True, timeout=30)
    assert rk_ro_md.returncode == 0 and "not run (--report-only; 1 prior sanitizer kills)" in rk_ro_md.stdout, rk_ro_md

    # All candidates fail on first attempt and enter serial confirmation: ETA appears during first pass too
    pend_dir = Path(scratch) / "pending_eta"
    pend_dir.mkdir(parents=True, exist_ok=True)
    (pend_dir / "f.c").write_text(
        "int a(int len) { return len < 4; }\n"
        "int b(int len) { return len < 8; }\n"
        "int c(int len) { return len < 12; }\n"
    )
    pend_test = "if grep -q '<=' f.c; then sleep 0.55; exit 1; fi; exit 0"
    pend_env = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="0.05")
    rp_pend = subprocess.run(
        [binary, "analyze", "--dir", str(pend_dir), "--source-only", "--no-config",
         "--format", "json", "--jobs", "1", "--build-cmd", "true", "--test-cmd", "true",
         "--sanitizer-build-cmd", "true", "--sanitizer-test-cmd", pend_test,
         "--rule", "comparison-boundary", "f.c"],
        env=pend_env, capture_output=True, text=True, timeout=45)
    assert rp_pend.returncode == 0, rp_pend
    pend_lines = [ln for ln in rp_pend.stderr.splitlines() if "[tmtc] sanitizer-progress " in ln]
    assert any("ETA ~" in ln and "confirming" not in ln for ln in pend_lines), pend_lines
    assert any("confirming" in ln for ln in pend_lines), pend_lines

    print(f"[cli] Sanitizer scope and progress PICT matrix: {len(rows)}/{len(rows)} rows verified.")


if __name__ == "__main__":
    main()
