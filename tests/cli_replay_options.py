"""Replay selection, diagnostic privacy and accounting across both execution modes."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

binary = str(Path(sys.argv.pop(1)).resolve())
build = '"$CC" sample.c -o app'
failure = './app || { echo marker-473 >&2; exit 17; }'


class Replay(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.src = self.root / "sample.c"
        self.src.write_text('int f(int n) { return n > 3; }\nint main(void) { return !f(4) || f(3); }\n')

    def check(self, *args, test=failure, compile=build, line="sample.c:1", rc=0, mode="analyze"):
        cmd = [binary, mode, "--no-config", "--format", "json", *args]
        if line:
            cmd += ["--lines", line]
        if mode == "analyze":
            cmd += ["--build-cmd", compile, "--test-cmd", test]
        else:
            cmd += ["sample.c"]
        p = subprocess.run(cmd, cwd=self.root, text=True, capture_output=True)
        self.assertEqual(p.returncode, rc, p.stderr + p.stdout[:800])
        return json.loads(p.stdout)

    def test_union(self):
        rows = self.check("--source-only")["findings"]
        ids = [m["id"] for m in rows if m["verdict"] == "killed"]
        self.assertGreaterEqual(len(ids), 2)
        a, b = ids[:2]
        with open("verification/pict/replay_options.tsv") as table:
            for row in csv.DictReader(table, delimiter="\t"):
                with self.subTest(row=row):
                    opts = ["-j", "2"] if row["Jobs"] == "split" else ["-j2"]
                    verbose = row["Details"] == "on"
                    if verbose:
                        opts.append("--trial-stderr")
                    order = {"forward": [a, b], "reverse": [b, a], "overlap": [a[:12], b, a, b]}
                    for key in order[row["Order"]]:
                        opts.append("--candidate=" + key)
                    found = self.check("--source-only", *opts)["findings"]
                    self.assertCountEqual([m["id"] for m in found], [a, b])
                    for m in found:
                        self.assertEqual("marker-473" in str(m), verbose)
                        self.assertEqual("exit=17 signal=0" in str(m), verbose)

    def test_ids(self):
        self.src.write_text("int f(int n) { while (n && n) { break; }\nreturn (n > 3) + (n > 3); }\n")
        def ids(profile):
            rows = self.check("--mutators", profile, "--rule", "comparison-boundary",
                              line="sample.c:2", mode="list")["findings"]
            self.assertEqual(len({m["id"] for m in rows}), 2)
            return [m["id"] for m in rows]
        for profile in ("full", "source-only"):
            self.assertEqual(ids(profile), ids("targeted"))

    def test_baseline_upgrade(self):
        old = self.root / "old.tsv"
        original = "BLV1\t5c613244de2960fc\tsample.c\n"
        old.write_text(original)
        for flag in ("--baseline", "--write-baseline"):
            self.check("--source-only", flag, old, rc=1)
            self.assertEqual(old.read_text(), original)
        self.check("--source-only", "--write-baseline", old, "--replace-baseline", test="true", rc=2)
        self.assertIn("BLV2\t", old.read_text())
        self.check("--source-only", "--baseline", old, test="true")

    def test_include(self):
        (self.root / "inc").mkdir()
        (self.root / "inc/limit.h").write_text("#define LIMIT 3\n")
        (self.root / "included.c").write_text('#include <limit.h>\nint f(int n) { return n > LIMIT; }\n')
        self.src.write_text('#include "included.c"\nint main(void) { return !f(4) || f(3); }\n')
        (self.root / "a.c").write_text("int unrelated;\n")
        result = self.check("--source-only", "--fail-on-parse-error", line="included.c:2",
                            compile='"$CC" -c a.c && "$CC" -Iinc sample.c -o app')
        self.assertGreater(result["summary"]["killed"], 0)

    def test_mixed_include(self):
        self.src.write_text("int f(int x, int y) { return x && y; }\n")
        (self.root / "main.c").write_text("int f(int,int); int main(void) { return !f(1,1); }\n")
        (self.root / "bridge.h").write_text('#include "sample.c"\n')
        direct = '"$CC" sample.c main.c -o app'
        other = '"$CC" harness.c -o replay'
        with open("verification/pict/mixed_include.tsv") as table:
            for row in csv.DictReader(table, delimiter="\t"):
                with self.subTest(row=row):
                    included = row["Include"] != "unrelated"
                    header = "sample.c" if row["Include"] == "direct" else "bridge.h"
                    harness = (f'#include "{header}"\nint main(void) {{ return f(0,1); }}\n'
                               if included else "int main(void) { return 0; }\n")
                    (self.root / "harness.c").write_text(harness)
                    commands = (direct, other) if row["Order"] == "first" else (other, direct)
                    report = self.check("--full", "--rule", "logical-op",
                                        line="sample.c:1" if row["Scope"] == "lines" else None,
                                        compile=" && ".join(commands), test="./replay && ./app",
                                        rc=0 if included else 2)
                    self.assertEqual(report["summary"]["killed"], int(included))
                    self.assertEqual(report["summary"]["source_replays"], int(included))
                    self.assertEqual(report["summary"]["probe_replays"], int(not included))

    def test_removed_harness(self):
        self.src.write_text("int f(int n) { return n > 3; }\n")
        (self.root / "main.c").write_text("int f(int); int main(void) { return !f(4); }\n")
        (self.root / "template").write_text('#include "sample.c"\nint main(void) { return f(3); }\n')
        compile = ('"$CC" sample.c main.c -o app && cp template generated.c && '
                   '"$CC" generated.c -o replay && rm generated.c')
        p = subprocess.run([binary, "analyze", "--no-config", "--lines", "sample.c:1",
                            "--rule", "comparison-boundary", "--build-cmd", compile,
                            "--test-cmd", "./replay && ./app"], cwd=self.root, capture_output=True, text=True)
        self.assertEqual(p.returncode, 2, p)
        self.assertIn("include graph", p.stderr)
        self.assertIn("--source-only", p.stderr)
        self.check("--source-only", "--rule", "comparison-boundary", compile=compile, test="./replay && ./app")

    def test_unscanned_target(self):
        (self.root / "target.h").write_text("static int f(int n) { return n > 3; }\n")
        self.src.write_text('#include "target.h"\nint check(void) { return f(3); }\n')
        for direct in (False, True):
            for paths in ([], ["sample.c", "target.h"]):
                with self.subTest(direct=direct, paths=paths):
                    main = 'int check(void);' if direct else '#include "sample.c"'
                    (self.root / "harness.c").write_text(main + '\nint main(void) { return check(); }\n')
                    cmd = '"$CC" harness.c ' + ('sample.c ' if direct else '') + '-o app'
                    p = subprocess.run([binary, "analyze", "--no-config", "--lines", "sample.c:1",
                                        "--lines", "sample.c:2", "--lines", "target.h:1", *paths,
                                        "--rule", "comparison-boundary", "--build-cmd", cmd, "--test-cmd", "./app",
                                        "--fail-on-empty", "--fail-on-parse-error", "--format", "json"],
                                       cwd=self.root, capture_output=True, text=True)
                    self.assertEqual(p.returncode, 0, p)
                    result = json.loads(p.stdout)
                    self.assertEqual(result["summary"]["killed"], 1)
                    scan = result["scan"]
                    self.assertEqual(scan.get("unscanned_files", []), [] if direct else ["sample.c"])
                    self.assertEqual(scan.get("unscanned_count", 0), int(not direct))
                    if not direct:
                        self.assertIn("sample.c", str(scan["diagnostics"]))
                        self.assertIn("not scanned: sample.c", p.stderr)
                        self.assertIn("--source-only", p.stderr)
                        self.assertIn("--parse-arg", p.stderr)

    def test_missing_env(self):
        rows = self.check(test="env -i ./app", rc=3)["findings"]
        self.assertTrue(rows)
        for name in ("TMT_C_TRACE_DIR", "TMT_C_MUTANT"):
            self.assertIn(name, rows[0]["detail"])

    def test_unstable(self):
        self.src.write_text(self.src.read_text().replace(" || f(3)", ""))
        test = './app && if test -n "$TMT_C_MUTANT"; then echo marker-473 >&2; exit 19; fi'
        for options in ([], ["--trial-stderr"]):
            rows = self.check("--rule", "comparison-boundary", "--verify-survivors", *options,
                              test=test, rc=3)["findings"]
            self.assertEqual(rows[0]["verdict"], "unstable")
            self.assertIn("exit=19 signal=0 reached=1", rows[0]["detail"])
            self.assertEqual("marker-473" in str(rows), bool(options))

    def test_recheck(self):
        self.src.write_text("int f(int n) { return n && n; }\nint main(void) { return !f(3); }\n")
        test = ('case "$TMT_C_TRACE_DIR" in */recheck-*) exit 21;; esac; '
                './app && if test -n "$TMT_C_MUTANT"; then exit 18; fi')
        rows = self.check("--full", "--rule", "logical-op", test=test, rc=3)["findings"]
        self.assertIn("trace integrity failure during serial recheck", rows[0]["detail"])
        self.assertIn("recheck exit=21 signal=0", rows[0]["detail"])

    def test_failed_recheck_control_stderr(self):
        self.src.write_text("int f(int n) { return n && n; }\nint main(void) { return !f(3); }\n")
        test = ('case "$TMT_C_TRACE_DIR" in '
                '"") echo control-marker >&2; exit 20;; '
                '*/recheck-*) echo replay-marker >&2; exit 21;; esac; '
                './app && if test -n "$TMT_C_MUTANT"; then exit 18; fi')
        for options in ([], ["--trial-stderr"]):
            row = self.check("--full", "--rule", "logical-op", *options, test=test, rc=3)["findings"][0]
            detail = row["detail"]
            self.assertIn("control exit=20 signal=0", detail)
            self.assertIn("recheck exit=21 signal=0", detail)
            self.assertEqual("control stderr=control-marker" in detail, bool(options))

    def test_signal(self):
        test = './app || { echo %s >&2; kill -TERM $$; }' % ("discard" + "x"*1500 + "tail-end")
        rows = self.check("--source-only", "--trial-stderr", "--rule", "comparison-boundary",
                          test=test)["findings"]
        self.assertIn("signal=15", rows[0]["detail"])
        self.assertTrue(rows[0]["detail"].endswith("tail-end"))
        self.assertNotIn("discard", rows[0]["detail"])

    def test_timeouts(self):
        for options in ([], ["--timeout-as-killed"]):
            report = self.root / "summary.jsonl"
            result = self.check("--source-only", "--rule", "comparison-boundary", "--timeout", "1",
                                "--jsonl-out", str(report), *options, test="./app || sleep 20", rc=0 if options else 3)
            self.assertEqual(result["findings"][0]["verdict"], "killed" if options else "timeout")
            for summary in (result["summary"], json.loads(report.read_text().splitlines()[0])):
                self.assertEqual(summary["timed_out"], 1)
                self.assertEqual(summary["incomplete"], 0 if options else 1)


if __name__ == "__main__":
    unittest.main()
