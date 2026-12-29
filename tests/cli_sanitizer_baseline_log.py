"""PICT matrix (sanitizer_baseline_log.tsv). Check the failing sanitizer phase, output limits and publication of its log."""
import json
import os
import stat
import shlex
import signal
import subprocess
import time
import unittest

from cli_gate_flags import Case, SMALL, table, tmtc

FLAG = "--sanitizer-baseline-log"


class Log(Case):
    def test_table(self):
        self.each_row(table("sanitizer_baseline_log"), self.check)

    def check(self, i, row):
        source, outcome, fmt, target = (row[k] for k in ("ConfigSource", "Outcome", "Format", "Target"))
        proj = self.project(str(i), {"a.c": SMALL})
        path = "missing/log" if target == "missing_dir" else "san.log"
        log = proj / path
        if target == "existing_file":
            log.write_text("old")
        if "toml" in source:
            name = path if source == "toml" else "unused"
            (proj / "tmt.toml").write_text(f'[c]\nsanitizer_baseline_log = "{name}"\n')
        args = [FLAG, path] if source.startswith("cli") else []
        if target == "symlink":
            (proj / "original").write_text("old")
            log.symlink_to("original")
        fail = "sh fail.sh"
        size = 16777216 if outcome == "large" else 5000
        (proj / "fail.sh").write_text(f"echo FIRST; echo DIAGNOSTIC >&2; head -c {size} /dev/zero; "
                                      f"head -c {size} /dev/zero | tr '\\000' x >&2; echo LAST >&2; exit 7\n")
        build = fail if outcome == "build_fail" else "echo previous"
        test = {"pass": "true", "build_fail": "true", "timeout": "sleep 2"}.get(outcome, fail)
        if outcome == "timeout":
            args += ["--sanitizer-baseline-timeout", "0.1"]
        res = self.run_tmtc(proj, "analyze", "--source-only", "--rule", "comparison-boundary",
                            "--sanitizer-scope", "all", "--format", fmt, "--no-fail-on-gaps", "--build-cmd", "true", "--test-cmd", "true",
                            "--sanitizer-build-cmd", build, "--sanitizer-test-cmd", test, *args, "a.c")
        self.assertEqual(res.returncode, 0 if outcome == "pass" else 1, res.stderr)
        requested = source != "none" and outcome != "pass"
        saved = requested and target not in ("missing_dir", "symlink")
        self.assertFalse((proj / "unused").exists())
        self.assertEqual("sanitizer baseline log: " + path in res.stderr, saved, res.stderr)
        if fmt in ("json", "jsonl"):
            report = json.loads(res.stdout.splitlines()[0])
            self.assertEqual(report.get("sanitizer_baseline_log"), path if saved else None)
        else:
            label = {"markdown": f"`{path}`", "html": f"<code>{path}</code>", "text": path}[fmt]
            self.assertEqual("Sanitizer baseline log: " + label in res.stdout, saved)
        if not saved:
            if requested:
                self.assertIn("warning", res.stderr)
            if target in ("existing_file", "symlink"):
                self.assertEqual(log.read_text(), "old")
            else:
                self.assertFalse(log.exists())
            return
        data = log.read_bytes()
        phase = "build" if outcome == "build_fail" else "test"
        self.assertTrue(data.startswith(f"phase: sanitizer-{phase}\ncommand: {build if phase == 'build' else test}\n".encode()))
        if outcome == "timeout":
            self.assertIn(b"timed_out: true", data)
            self.assertIn(b"--sanitizer-baseline-timeout", data)
            self.assertNotIn(b"raise it with --timeout ", data)
        else:
            self.assertIn("Last output:", res.stderr)
            self.assertIn("LAST", res.stderr)
            self.assertNotIn("DIAGNOSTIC", res.stderr)
            self.assertIn(b"exit_code: 7\nterm_sig: 0\ntimed_out: false\n", data)
            suffix = b" (truncated at 16777216 bytes)" if outcome == "large" else b""
            for stream, start in [(b"stdout", b"FIRST\n"), (b"stderr", b"DIAGNOSTIC\n")]:
                marker = b"--- " + stream + suffix + b" ---\n"
                expected = (start + (b"x" * size if stream == b"stderr" else bytes(size)) + (b"LAST\n" if stream == b"stderr" else b""))[:16777216]
                offset = data.index(marker) + len(marker)
                end = data.index(b"\n--- stderr", offset) if stream == b"stdout" else len(data)
                self.assertEqual(end - offset, len(expected))
                self.assertTrue(data.startswith(expected, offset))

    def test_extra(self):
        for i, (fmt, target, outcome) in enumerate([("html", "new_file", "test_fail"), ("jsonl", "new_file", "large"),
                                                     ("json", "symlink", "test_fail")]):
            self.check(i, dict(ConfigSource="cli", Outcome=outcome, Format=fmt, Target=target))

    def run_log(self, proj, test="false", *extra, build="true", path="san.log"):
        return subprocess.run([tmtc, "analyze", "--source-only", "--rule", "comparison-boundary",
                               "--format", "json", "--no-fail-on-gaps", "--build-cmd", "true",
                               "--test-cmd", "true", "--sanitizer-scope", "all", "--sanitizer-build-cmd",
                               build, "--sanitizer-test-cmd", test, FLAG, path, *extra, "a.c"],
                              cwd=proj, capture_output=True, text=True, timeout=15)

    def test_resume(self):
        proj = self.project("resume", {"a.c": SMALL})
        marker = self.root / "fail"
        args = (proj, f"test ! -f {shlex.quote(str(marker))}", "--checkpoint", "db")
        first = self.run_log(*args)
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertTrue((proj / "db").exists())
        marker.touch()
        failed = self.run_log(*args)
        self.assertEqual(failed.returncode, 1, failed.stderr)
        self.assertEqual(json.loads(failed.stdout)["sanitizer_baseline_log"], "san.log")
        marker.unlink()
        resumed = self.run_log(*args)
        self.assertNotIn("fingerprint mismatch", resumed.stderr)
        self.assertEqual(resumed.returncode, 0, resumed.stderr)
        self.assertTrue((proj / "db").exists())
        self.assertEqual(json.loads(resumed.stdout)["summary"]["survived"], json.loads(first.stdout)["summary"]["survived"])

    def test_resume_non_regular_log(self):
        for kind in ("directory", "directory_link", "file_link"):
            with self.subTest(kind=kind):
                proj = self.project(kind, {"a.c": SMALL})
                log = proj / "san.log"
                target = log if kind == "directory" else proj / "target"
                if kind != "file_link":
                    target.mkdir()
                changed = target if kind == "file_link" else target / "input.h"
                changed.write_text("before")
                if target != log:
                    log.symlink_to(target.name)
                args = (proj, "true", "--checkpoint", "db")
                first = self.run_log(*args)
                self.assertEqual(first.returncode, 0, first.stderr)
                self.assertTrue((proj / "db").exists())
                changed.write_text("after")
                resumed = self.run_log(*args)
                self.assertIn("fingerprint mismatch", resumed.stderr)

    def test_late_collision(self):
        proj = self.project("collision", {"a.c": SMALL, "report": "keep"})
        command = f"ln {shlex.quote(str(proj / 'report'))} {shlex.quote(str(proj / 'san.log'))} && exit 7"
        res = self.run_log(proj, command, "--html-out", "report")
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn("warning: could not save sanitizer baseline log", res.stderr)
        self.assertIn("same file", res.stderr)
        self.assertNotIn("sanitizer_baseline_log", json.loads(res.stdout))
        self.assertEqual((proj / "report").read_text(), "keep")

    def test_control_chars(self):
        proj = self.project("control", {"a.c": SMALL})
        path = "san\x1b[31m.log"
        res = self.run_log(proj, "false", "--html-out", "report.html", "--markdown-out", "report.md", path=path)
        self.assertEqual(json.loads(res.stdout)["sanitizer_baseline_log"], path)
        for output in (res.stderr, (proj / "report.html").read_text(), (proj / "report.md").read_text()):
            self.assertIn("san.log", output)
            self.assertNotIn("\x1b", output)
        bad = self.run_tmtc(proj, "list", "--bad\x1b[31m", "a.c")
        self.assertEqual(bad.returncode, 1)
        self.assertNotIn("\x1b", bad.stderr)

    def test_fifo(self):
        proj = self.project("fifo", {"a.c": SMALL})
        os.mkfifo(proj / "san.log")
        res = self.run_log(proj)
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn("warning", res.stderr)
        self.assertIn("regular file", res.stderr)
        self.assertNotIn("sanitizer_baseline_log", json.loads(res.stdout))

    def test_replace(self):
        proj = self.project("replace", {"a.c": SMALL, "original": "keep"})
        os.link(proj / "original", proj / "san.log")
        res = self.run_log(proj)
        self.assertEqual((proj / "original").read_text(), "keep")
        self.assertEqual(json.loads(res.stdout)["sanitizer_baseline_log"], "san.log")
        self.assertEqual(stat.S_IMODE((proj / "san.log").stat().st_mode), 0o600)

    def test_limit(self):
        for extra in (0, 1):
            proj = self.project(str(extra), {"a.c": SMALL})
            res = self.run_log(proj, f"head -c {16777216 + extra} /dev/zero; exit 1")
            self.assertEqual(res.returncode, 1, res.stderr)
            log = proj / "san.log"
            self.assertEqual(stat.S_IMODE(log.stat().st_mode), 0o600)
            data = log.read_bytes()
            self.assertEqual(b"stdout (truncated" in data, bool(extra))
            self.assertEqual(data.count(b"\0"), 16777216)

    def test_build_scan_past_limit(self):
        proj = self.project("scan", {"a.c": SMALL})
        build = ("python3 -c 'import os, stat; assert stat.S_ISFIFO(os.fstat(1).st_mode)' || exit 9; "
                 "head -c 16777216 /dev/zero; echo '] Killed'; exit 2")
        res = self.run_log(proj, build=build)
        self.assertEqual(res.returncode, 1, res.stderr)
        with (proj / "san.log").open("rb") as log:
            header = log.read(1024)
        self.assertIn(b"exit_code: 2", header)
        self.assertIn(b"stopped by a signal", header)
        self.assertIn(b"stdout (truncated", header)

    def test_detail(self):
        proj = self.project("detail", {"a.c": SMALL})
        res = self.run_log(proj, "true", build=f"$CC -c a.c -o {shlex.quote(str(self.root / 'a.o'))} || true")
        self.assertEqual(res.returncode, 1, res.stderr)
        data = (proj / "san.log").read_text()
        self.assertIn("exit_code: 0\n", data)
        self.assertIn("detail: ", data)
        self.assertIn("outside", data)

    def test_child_signal(self):
        proj = self.project("signal", {"a.c": SMALL})
        path = 'san<&".log'
        res = self.run_tmtc(proj, "analyze", "--source-only", "--rule", "comparison-boundary",
                            "--format", "json", "--html-out", "report.html", "--build-cmd", "true",
                            "--test-cmd", "true", "--sanitizer-scope", "all", "--sanitizer-build-cmd", "true",
                            "--sanitizer-test-cmd", "kill -TERM $$", FLAG, path, "a.c")
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertEqual(json.loads(res.stdout)["sanitizer_baseline_log"], path)
        self.assertIn(f"term_sig: {signal.SIGTERM.value}\n", (proj / path).read_text())
        self.assertIn("<code>san&lt;&amp;&quot;.log</code>", (proj / "report.html").read_text())

    def test_interrupted(self):
        proj = self.project("interrupt", {"a.c": SMALL, "san.log": "old"})
        ready = self.root / "ready"
        args = [tmtc, "analyze", "--source-only", "--rule", "comparison-boundary", "--format", "json",
                "--build-cmd", "true", "--test-cmd", "true", "--sanitizer-scope", "all",
                "--sanitizer-build-cmd", "true", "--sanitizer-test-cmd", f"touch {shlex.quote(str(ready))} && sleep 15",
                FLAG, "san.log", "a.c"]
        with subprocess.Popen(args, cwd=proj, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
            deadline = time.monotonic() + 30
            while not ready.exists() and proc.poll() is None and time.monotonic() < deadline:
                time.sleep(0.02)
            proc.send_signal(signal.SIGINT)
            out, err = proc.communicate(timeout=30)
            self.assertTrue(ready.exists(), err)
            self.assertEqual(proc.returncode, 130, err)
            self.assertNotIn("sanitizer_baseline_log", json.loads(out))
            self.assertEqual((proj / "san.log").read_text(), "old")

    def test_invalid(self):
        proj = self.project("invalid", {"a.c": SMALL})
        for other in ("--out", "--json-out", "--checkpoint", "--baseline"):
            res = self.run_tmtc(proj, "analyze", FLAG, "log", other, "./log", "a.c")
            self.assertEqual(res.returncode, 1)
            self.assertIn(FLAG, res.stderr)
            self.assertIn(other, res.stderr)
        for value in ("", "-foo", "x" * 512):
            res = self.run_tmtc(proj, "list", "--no-config", FLAG, value, "a.c")
            self.assertEqual(res.returncode, 1)
            self.assertIn(FLAG, res.stderr)
            (proj / "tmt.toml").write_text(f'sanitizer_baseline_log = "{value}"\n')
            res = self.run_tmtc(proj, "list", "a.c")
            self.assertEqual(res.returncode, 1)
            self.assertIn("sanitizer_baseline_log", res.stderr)


if __name__ == "__main__":
    unittest.main()
