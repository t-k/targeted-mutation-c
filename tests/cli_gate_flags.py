#!/usr/bin/env python3
"""The gates that stop a run, or keep it from doing harm.

- Mutants of code that sends signals do not run without --allow-signal-code (signal_gate.tsv, signal_rebuild.tsv)
- --fail-on-gaps / --no-fail-on-gaps and `baseline --out` (gap_gate.tsv)
- Two options that name one file are refused before anything is written (output_paths.tsv, output_inputs.tsv)
- The sections of tmt.toml (config_sections.tsv)

No signal is ever sent: the functions the targets call are stubs of the test program. A pr-revert
mutant that puts such a call back is tested in cli_limits.py, which has a Git repository.

Usage: cli_gate_flags.py <tmtc> <verification/pict>
"""
from concurrent.futures import ThreadPoolExecutor
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
pict = Path(sys.argv.pop(2)).resolve()
tmtc = str(Path(sys.argv.pop(1)).resolve())
SMALL = "int small(int a) { return a < 3; }\n"
WORKERS = 4


def table(name):
    with open(pict / f"{name}.tsv", newline="") as f:
        return list(csv.DictReader(f, delimiter="\t"))


class Case(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def project(self, name, files):
        proj = self.root / name
        proj.mkdir()
        for path, text in files.items():
            (proj / path).write_text(text)
        return proj

    def run_tmtc(self, proj, *args):
        return subprocess.run([tmtc, *map(str, args)], cwd=proj, capture_output=True, text=True, timeout=300,
                              stdin=subprocess.DEVNULL)

    def each_row(self, rows, check):
        """check(number, row) for every row, a few at a time; every failure is reported with its row"""
        with ThreadPoolExecutor(WORKERS) as pool:
            jobs = [(row, pool.submit(check, i, row)) for i, row in enumerate(rows)]
        self.assertTrue(jobs)
        for row, job in jobs:
            with self.subTest(**row):
                job.result()


class SignalGate(Case):
    NAMES = ("kill", "killpg", "raise", "pthread_kill", "tkill", "tgkill", "sigqueue", "pidfd_send_signal")
    # The program tells, outside the project, which file's mutant it ran with
    TEST = ("#include <stdio.h>\n#include <stdlib.h>\nint small(int); int sends(int);\n"
            + "".join(f"int {n}(int a, int b) {{ (void)a; (void)b; return 0; }}\n" for n in NAMES)
            + "int stub_syscall(int n, int a, int b) { (void)n; (void)a; (void)b; return 0; }\n"
              "int main(void) {\n"
              "  const char *file = getenv(\"TMT_MUTANT_FILE\");\n"
              "  if (file) { FILE *f = fopen(LOG, \"a\"); if (f) { fprintf(f, \"%s\\n\", file); fclose(f); } }\n"
              "  return !(small(2) == 1 && small(4) == 0 && sends(2) == 1 && sends(4) == 0);\n}\n")

    def source(self, row):
        name = row["Call"]
        text, sends = "".join(f"int {n}(int, int);\n" for n in self.NAMES), f"{name}(0, 0)"
        if row["Form"] == "pointer":
            text += f"static int (*const send)(int, int) = {name};\n"
            sends = "send(0, 0)"
        elif row["Form"] == "macro":
            text += f"#define SEND {name}\n"
            sends = "SEND(0, 0)"
        elif row["Form"] == "syscall":
            text += f"#define SYS_{name} 1\nint stub_syscall(int, int, int);\n"
            sends = f"stub_syscall(SYS_{name}, 0, 0)"
        if row["Where"] == "condition":
            return text + f"int sends(int a) {{ return a < 3 && {sends} == 0; }}\n"
        before = row.get("Before", "plain")
        if before == "endif":
            sends = f"0;\n#ifdef NOWHERE\n#endif\n{sends}"  # the call starts a statement
        elif before == "macro_word":
            text += "#define IGNORE_RESULT\n"
            sends = f"0; IGNORE_RESULT {sends}"
        elif before == "spliced":
            sends = f"{sends[:2]}\\\n{sends[2:]}"
        # as in the accident of 2026-12-16: the mutated function sends nothing itself
        return (text + "static int belongs(int a) { return a < 3; }\n"
                f"int sends(int a) {{ if (belongs(a)) {{ (void){sends}; return 1; }} return 0; }}\n")

    def test_table(self):
        self.each_row(table("signal_gate"), self.check)

    def check(self, i, row):
        proj = self.project(f"p{i}", {"a.c": SMALL, "sig.c": self.source(row), "t.c": self.TEST})
        log = self.root / f"log{i}"
        targets = ["sig.c"] if row["Files"] == "only" else ["a.c", "sig.c"]
        allow = ["--allow-signal-code"] if row["Allow"] == "yes" else []
        if row["Command"] == "list":
            res = self.run_tmtc(proj, "list", "--format", "json", "--quiet", *allow, *targets)
        else:
            res = self.run_tmtc(proj, "analyze", "--format", "json", "--quiet", *allow,
                                *(["--source-only", "--mutators", "targeted"] if row["Command"] == "source_only" else []),
                                "--build-cmd", f"$CC '-DLOG=\"{log}\"' a.c sig.c t.c -o t", "--test-cmd", "./t", *targets)
        shown = (res.returncode, res.stderr[-1500:], res.stdout[:1500])
        found = json.loads(res.stdout)["findings"]
        signal = [m for m in found if m["file"] == "sig.c"]
        other = [m for m in found if m["file"] == "a.c"]
        self.assertTrue(signal, shown)
        self.assertEqual(bool(other), row["Files"] == "mixed", shown)
        self.assertEqual(res.stderr.count(f"sig.c calls {row['Call']}(): a mutant of it may signal"), 1, shown)
        self.assertNotIn("a.c calls", res.stderr)
        ran = set(log.read_text().split()) if log.exists() else set()
        refused = row["Allow"] == "no"
        for m in signal:
            self.assertEqual(m["verdict"] == "ignored", refused, (m, shown))
            if refused:
                self.assertIn("--allow-signal-code", m["detail"], shown)
        for m in other:
            self.assertNotEqual(m["verdict"], "ignored", shown)
        if row["Command"] == "list":
            self.assertEqual(res.returncode, 0, shown)
        elif refused and row["Files"] == "only":
            self.assertEqual((res.returncode, ran), (1, set()), shown)
            self.assertIn("code that sends signals", res.stderr)
        else:
            self.assertEqual(res.returncode, 2, shown)  # a < 3 has gaps in every file
            want = {"a.c"} if row["Files"] == "mixed" else set()
            self.assertEqual(ran, want if refused else want | {"sig.c"}, shown)

    def test_code_of_the_accident(self):
        """Every mutant of tmtc's own proc_stop.c, that of belongs() among them (list runs nothing)"""
        res = self.run_tmtc(ROOT, "list", "--no-config", "--format", "json", "--quiet", "--mutators", "full",
                            *[f"--parse-arg=-I{d}" for d in ("src/c", "src/runtime", "src/generated")], "src/c/proc_stop.c")
        self.assertEqual(res.returncode, 0, res.stderr[-1500:])
        found = json.loads(res.stdout)["findings"]
        self.assertIn("belongs", {m["fn"] for m in found})
        self.assertEqual({m["verdict"] for m in found}, {"ignored"})

    def test_every_file_is_named(self):
        row = {"Call": "kill", "Form": "call", "Where": "elsewhere"}
        proj = self.project("p", {"a.c": self.source(row), "b.c": SMALL.replace("small", "other"),
                                  "d.c": self.source(row).replace("sends(int", "again(int")})
        res = self.run_tmtc(proj, "list", "--quiet")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual([res.stderr.count(f"{n}.c calls kill()") for n in "abd"], [1, 0, 1], res.stderr)

    def test_not_settable_by_the_project(self):
        proj = self.project("p", {"a.c": SMALL, "tmt.toml": "allow_signal_code = true\n"})
        res = self.run_tmtc(proj, "list", "a.c")
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn("unknown config key 'allow_signal_code'", res.stderr)

    def test_report_only_runs_no_mutant(self):
        row = {"Call": "kill", "Form": "call", "Where": "elsewhere"}
        proj = self.project("p", {"a.c": SMALL, "sig.c": self.source(row), "t.c": self.TEST})
        res = self.run_tmtc(proj, "analyze", "--format", "json", "--report-only", "--build-cmd",
                            f"$CC '-DLOG=\"{self.root / 'log'}\"' a.c sig.c t.c -o t", "--test-cmd", "./t", "sig.c")
        self.assertEqual(res.returncode, 0, res.stderr[-1500:])
        self.assertFalse((self.root / "log").exists())

    KILL = {"Call": "kill", "Form": "call", "Where": "elsewhere"}
    PLAIN = "int sends(int a) { return a < 3; }\n"

    def mixed(self, sig=None):
        return self.project("p", {"a.c": SMALL, "sig.c": sig or self.source(self.KILL), "t.c": self.TEST})

    def build(self, log="log"):
        return f"$CC '-DLOG=\"{self.root / log}\"' a.c sig.c t.c -o t"

    def analyze(self, proj, *args, build=None):
        """(the exit code, the report); self.shown and self.stderr tell more"""
        res = self.run_tmtc(proj, "analyze", "--no-config", "--format", "json", "--quiet", "--build-cmd", build or self.build(), *args)
        self.shown, self.stderr = (res.returncode, res.stderr[-1500:], res.stdout[:1500]), res.stderr
        return res.returncode, json.loads(res.stdout)

    def verdicts(self, report, file):
        return {m["id"]: m["verdict"] for m in report["findings"] if m["file"] == file}

    def ran(self):
        path = self.root / "log"
        return set(path.read_text().split()) if path.exists() else set()

    def test_report_only_takes_the_checkpoint_of_the_run(self):
        proj, checkpoint = self.mixed(), self.root / "ck"
        args = ["--test-cmd", "./t", "--checkpoint", checkpoint, "a.c", "sig.c"]
        code, judged = self.analyze(proj, *args)
        self.assertEqual(code, 2, self.shown)
        kept = checkpoint.read_bytes()
        (self.root / "log").unlink()
        code, shown = self.analyze(proj, "--report-only", *args)
        self.assertEqual(code, 0, self.shown)
        for file in ("a.c", "sig.c"):
            self.assertEqual(self.verdicts(shown, file), self.verdicts(judged, file))
        self.assertEqual(set(self.verdicts(shown, "sig.c").values()), {"ignored"})
        self.assertEqual((checkpoint.read_bytes(), self.ran()), (kept, set()))
        code, again = self.analyze(proj, *args)  # and a run goes on from it
        self.assertEqual(self.verdicts(again, "a.c"), self.verdicts(judged, "a.c"))
        self.assertEqual(self.ran(), set(), self.shown)

    def test_summary_counts_the_ignored(self):
        proj = self.mixed()
        listed = json.loads(self.run_tmtc(proj, "list", "--no-config", "--format", "json", "--quiet", "a.c", "sig.c").stdout)
        judged = self.analyze(proj, "--test-cmd", "./t", "a.c", "sig.c")[1]
        for report in (listed, judged):
            self.assertTrue(self.verdicts(report, "sig.c"))
            self.assertEqual(report["summary"]["ignored"], len(self.verdicts(report, "sig.c")), report["summary"])

    def test_every_shard_decides_alike(self):
        proj, ignored, total = self.mixed(), 0, 0
        for i in range(1, 4):
            with self.subTest(shard=i):
                shard = ["--test-cmd", "./t", "--shard", f"{i}/3"]
                # Nothing but refused mutants, whether this shard has one or not
                self.assertEqual(self.analyze(proj, *shard, "sig.c")[0], 1, self.shown)
                code, report = self.analyze(proj, *shard, "a.c", "sig.c")
                self.assertIn(code, (0, 2), self.shown)
                ignored += len(self.verdicts(report, "sig.c"))
                total += len(report["findings"])
        self.assertEqual(self.ran(), {"a.c"})
        self.assertTrue(0 < ignored < total)

    def test_refused_build_copies_need_no_test_cmd(self):
        """A source in two objects is judged by rebuilding it, which --test-file-cmd alone cannot do; one that
        is not judged at all asks for nothing"""
        proj = self.mixed()
        build = (f"$CC '-DLOG=\"{self.root / 'log'}\"' -c a.c t.c && $CC -c sig.c -o one.o && $CC -DTWICE -c sig.c -o two.o && "
                 "$CC a.o t.o one.o -o t && $CC a.o t.o two.o -o u")
        args = ["--test-file-cmd", "./t && ./u", "--test-files", "t.c", "a.c", "sig.c"]
        code, report = self.analyze(proj, *args, build=build)
        self.assertEqual(code, 2, self.shown)
        self.assertEqual(set(self.verdicts(report, "sig.c").values()), {"ignored"}, self.shown)
        self.assertEqual(self.ran(), {"a.c"})
        code, report = self.analyze(proj, "--allow-signal-code", *args, build=build)
        self.assertEqual(code, 1, self.shown)
        self.assertIn("several objects", report["error"])

    def test_failed_instrumentation_keeps_the_ignored(self):
        proj = self.mixed()
        (proj / "bad.c").write_text("int bad(int a) { return a < 3; }\n")
        wrapper = proj / "cc.sh"  # the instrumented text of bad.c does not compile
        wrapper.write_text('#!/bin/sh\nfor arg in "$@"; do\n  case $arg in */inst/tu_*) grep -q "bad(" "$arg" && exit 1 ;; esac\n'
                           'done\nexec cc "$@"\n')
        wrapper.chmod(0o755)
        log = f"'-DLOG=\"{self.root / 'log'}\"'"
        os.environ["TMT_REAL_CC"] = str(wrapper)
        self.addCleanup(os.environ.pop, "TMT_REAL_CC", None)
        code, report = self.analyze(proj, "--test-cmd", "./t", "a.c", "bad.c", "sig.c", build=f"$CC {log} t.c a.c bad.c sig.c -o t")
        self.assertEqual(code, 3, self.shown)
        self.assertEqual(set(self.verdicts(report, "a.c").values()), {"error"}, self.shown)
        self.assertEqual(set(self.verdicts(report, "sig.c").values()), {"ignored"}, self.shown)
        self.assertEqual(self.ran(), set())

    def test_source_that_sends_only_while_it_is_compiled(self):
        """The build writes the file and puts the old text back: what was compiled counts"""
        proj = self.mixed(sig=self.PLAIN)
        (proj / "real.txt").write_text(self.source(self.KILL))
        (proj / "plain.txt").write_text(self.PLAIN)
        build = f"cp real.txt sig.c && {self.build()}; r=$?; cp plain.txt sig.c; exit $r"
        code, report = self.analyze(proj, "--test-cmd", "./t", "a.c", "sig.c", build=build)
        self.assertEqual((proj / "sig.c").read_text(), self.PLAIN)
        self.assertEqual(code, 2, self.shown)
        self.assertIn("sig.c calls kill()", self.stderr)
        self.assertEqual(set(self.verdicts(report, "sig.c").values()), {"ignored"}, self.shown)
        self.assertEqual(self.ran(), {"a.c"})

    def test_source_that_sends_once_the_tests_have_run(self):
        """The baseline writes the file after it was checked: the copy to rebuild is checked again"""
        proj = self.mixed(sig=self.PLAIN)
        (proj / "real.txt").write_text(self.source(self.KILL))
        code, report = self.analyze(proj, "--source-only", "--mutators", "targeted", "--jobs", "1", "--test-cmd",
                                    f"./t && cp real.txt '{proj}/sig.c' && cp real.txt sig.c", "sig.c")
        found = [m for m in report["findings"] if m["file"] == "sig.c"]
        self.assertTrue(found, self.shown)
        self.assertEqual({m["verdict"] for m in found}, {"error"}, self.shown)
        self.assertTrue(all("the source to rebuild calls kill()" in m["detail"] for m in found), found)
        self.assertEqual(self.ran(), set())

    def test_a_name_of_another_scope_may_be_the_function(self):
        """`using ::kill` in a header the check does not read; allowed, it runs"""
        text = "int other_kill(int a, int b);\n#define other_kill other::kill\n" + self.PLAIN
        for i, call in enumerate(("other::kill(0, 0)", "return::kill(0, 0)", "else::kill(0, 0)")):
            with self.subTest(call=call):
                proj = self.project(f"s{i}", {"a.c": SMALL, "sig.c": text + f"#ifdef __cplusplus\nvoid g() {{ {call}; }}\n#endif\n",
                                              "t.c": self.TEST})
                listed = json.loads(self.run_tmtc(proj, "list", "--no-config", "--format", "json", "--quiet", "sig.c").stdout)
                self.assertEqual({m["verdict"] for m in listed["findings"]}, {"ignored"})
                code, report = self.analyze(proj, "--test-cmd", "./t", "sig.c")
                self.assertEqual((code, self.ran()), (1, set()), self.shown)
                code, report = self.analyze(proj, "--test-cmd", "./t", "--allow-signal-code", "sig.c")
                self.assertEqual((code, self.ran()), (2, {"sig.c"}), self.shown)
                (self.root / "log").unlink()

    def test_rebuild_table(self):
        """The build of a copy changes the source after it was checked (signal_rebuild.tsv)"""
        self.each_row(table("signal_rebuild"), self.check_rebuild)

    def check_rebuild(self, i, row):
        log = self.root / f"log{i}"
        proj = self.project(f"r{i}", {"a.c": SMALL, "sig.c": self.PLAIN, "t.c": self.TEST, "unit.c": '#include "sig.c"\n'})
        add = {"same": ":", "harmless": "printf 'int late(void) { return 0; }\\n' >> sig.c",
               "call": "printf 'int kill(int, int);\\nint late(void) { return kill(0, 0); }\\n' >> sig.c",
               "nul": "printf '\\0' >> sig.c"}[row["Text"]]
        sources = f"'-DLOG=\"{log}\"' a.c {'sig.c' if row['Unit'] == 'itself' else 'unit.c'} t.c -o t"
        build = {"wrapped": f"$CC {sources}", "direct": f"cc -w {sources}", "falls_back": f"{{ $CC {sources} || cc -w {sources}; }}"}[row["Compiler"]]
        # Only where the text is a mutant's: the baseline and the check of the copy have the one of the project
        step = f"cp sig.c kept.txt; cmp -s sig.c '{proj}/sig.c' || {add}"
        after = "; r=$?; cp kept.txt sig.c; exit $r" if row["After"] == "put_back" else ""
        res = self.run_tmtc(proj, "analyze", "--no-config", "--format", "json", "--quiet", "--source-only", "--mutators", "targeted",
                            *(["--allow-signal-code"] if row["Allow"] == "yes" else []), "--build-cmd", f"{step}; {build}{after}",
                            "--test-cmd", "./t", "sig.c")
        shown = (res.returncode, res.stderr[-1500:], res.stdout[:1500])
        found = json.loads(res.stdout)["findings"]
        ran = set(log.read_text().split()) if log.exists() else set()
        self.assertTrue(found, shown)
        if row["Allow"] == "no" and row["Text"] in ("call", "nul"):
            says = "the source to rebuild " + ("calls kill()" if row["Text"] == "call" else "cannot be checked")
            self.assertEqual((res.returncode, ran), (3, set()), shown)
            self.assertEqual({m["verdict"] for m in found}, {"error"}, shown)
            self.assertTrue(all(says in m["detail"] for m in found), shown)
        else:
            self.assertEqual((res.returncode, ran), (2, {"sig.c"}), shown)
            self.assertNotIn("error", {m["verdict"] for m in found}, shown)

    def test_a_record_of_the_compile_that_is_damaged(self):
        """The build compiles a source that sends signals, puts the old one back and spoils what tmt-cc wrote"""
        log = '"$TMT_WORK_DIR"/signal-sources.log'
        spoil = {"gone": f"rm {log}", "empty": f": > {log}", "cut": f"head -c 30 {log} > cut && cat cut > {log}",
                 "cut_line": f"sed '$d' {log} > cut && cat cut > {log}", "nul": f"printf '\\0' >> {log}",
                 "directory": f"rm {log} && mkdir {log}", "fifo": f"rm {log} && mkfifo {log}",
                 "symlink": f"mv {log} {log}.kept && ln -s signal-sources.log.kept {log}", "other_build": f"sed 's/^................/0000000000000001/' {log} > cut && cat cut > {log}"}
        for name, damage in spoil.items():
            with self.subTest(name):
                proj = self.project(name, {"a.c": SMALL, "sig.c": self.PLAIN, "t.c": self.TEST, "real.txt": self.source(self.KILL),
                                           "plain.txt": self.PLAIN})
                build = f"cp real.txt sig.c && {self.build(name + '.log')}; r=$?; cp plain.txt sig.c; {damage}; exit $r"
                code, report = self.analyze(proj, "--test-cmd", "./t", "sig.c", build=build)
                self.assertEqual(code, 1, self.shown)
                self.assertEqual(set(self.verdicts(report, "sig.c").values()), {"ignored"}, self.shown)
                self.assertIn("signal-sources.log", self.stderr)
                self.assertFalse((self.root / f"{name}.log").exists())
                code, report = self.analyze(proj, "--test-cmd", "./t", "--allow-signal-code", "sig.c", build=build)
                self.assertEqual(code, 2, self.shown)

    def test_a_kept_work_directory(self):
        """What an earlier run left there, cut short or not, neither refuses nor allows"""
        proj, work = self.mixed(sig=self.PLAIN), self.root / "work"
        work.mkdir()
        (work / "signal-sources.log").write_text("0123")
        for i in range(2):
            code, report = self.analyze(proj, "--work-dir", work, "--test-cmd", "./t", "a.c", "sig.c", build=f"rm -f t; {self.build()}")
            self.assertEqual(code, 2, self.shown)
            self.assertNotIn("ignored", set(self.verdicts(report, "sig.c").values()), self.shown)
        (proj / "sig.c").write_text(self.source(self.KILL))
        code, report = self.analyze(proj, "--work-dir", work, "--test-cmd", "./t", "a.c", "sig.c")
        self.assertEqual(set(self.verdicts(report, "sig.c").values()), {"ignored"}, self.shown)

    COPIES = ("$CC -c a.c t.c '-DLOG=\"/dev/null\"' && $CC -c sig.c -o one.o && $CC -DTWICE -c sig.c -o two.o && "
              "$CC a.o t.o one.o -o t && $CC a.o t.o two.o -o u")

    def test_refused_build_copies_are_counted_once(self):
        proj = self.mixed()
        code, report = self.analyze(proj, "--test-cmd", "./t && ./u", "sig.c", build=self.COPIES)
        self.assertEqual(code, 1, self.shown)
        ids = [m["id"] for m in report["findings"]]
        self.assertTrue(ids)
        self.assertEqual(len(ids), len(set(ids)), ids)
        self.assertEqual((report["summary"]["ignored"], report["summary"]["mutants_total"]), (len(ids), len(ids)))

    def test_a_run_that_judges_nothing_keeps_the_baseline(self):
        proj, base = self.mixed(sig=self.PLAIN), self.root / "base.tsv"
        self.assertEqual(self.analyze(proj, "--test-cmd", "./t", "--write-baseline", base, "sig.c")[0], 2, self.shown)
        kept = base.read_bytes()
        self.assertIn(b"BLV2\t", kept)
        (proj / "sig.c").write_text(self.source(self.KILL))
        for args in (["--report-only"], ["--report-only", "--replace-baseline"], ["--replace-baseline"]):
            with self.subTest(args=args):
                code, _ = self.analyze(proj, "--test-cmd", "./t", "--write-baseline", base, *args, "sig.c")
                self.assertEqual(code, 1, self.shown)
                self.assertEqual(base.read_bytes(), kept)
        self.assertIn("judge", self.stderr)

    def test_an_ignored_and_an_unreached_mutant_keep_the_baseline(self):
        """Only a tmt:ignore on every mutant makes a run that judged none write"""
        proj, base = self.project("p", {"a.c": SMALL, "b.c": "int other(int a) { return a < 3; }\n",
                                        "t.c": "int small(int); int other(int);\nint main(int c, char **v) { (void)v; "
                                               "return c == 1 && !(small(2) && other(2)); }\n"}), self.root / "base.tsv"
        build = "$CC a.c b.c t.c -o t"
        self.assertEqual(self.analyze(proj, "--test-cmd", "./t", "--write-baseline", base, build=build)[0], 2, self.shown)
        kept = base.read_bytes()
        self.assertIn(b"BLV2\t", kept)
        (proj / "a.c").write_text(SMALL.replace("; }", "; /* tmt:ignore same */ }"))
        for args in ([], ["--replace-baseline"]):
            with self.subTest(args=args):
                code, report = self.analyze(proj, "--test-cmd", "./t none", "--write-baseline", base, *args, "a.c", "b.c", build=build)
                self.assertEqual({file: set(self.verdicts(report, file).values()) for file in ("a.c", "b.c")},
                                 {"a.c": {"ignored"}, "b.c": {"unreached"}}, self.shown)
                self.assertEqual((code, base.read_bytes()), (1, kept), self.shown)
                self.assertIn("the run judged no mutant", self.stderr)
        # Every mutant ignored: merged, the entries stay; replaced, none is left
        for args, left in (([], kept), (["--replace-baseline"], b"# targeted-mutation-c baseline schema 2\n")):
            with self.subTest(ignored="all", args=args):
                code, report = self.analyze(proj, "--test-cmd", "./t", "--write-baseline", base, *args, "a.c", build=build)
                self.assertEqual({m["verdict"] for m in report["findings"]}, {"ignored"}, self.shown)
                self.assertEqual((code, base.read_bytes()), (0, left), self.shown)


class OutputPaths(Case):
    """Two options that name one file: the second report would destroy the first, or a file of the user"""

    OPTIONS = ("--checkpoint", "--baseline", "--write-baseline", "--out", "--json-out", "--jsonl-out", "--sarif-out",
               "--markdown-out", "--html-out", "--emit-todos")

    def test_table(self):
        self.each_row(table("output_paths"), self.check)

    def test_input_paths(self):
        def check(i, row):
            proj = self.project(f"input{i}", {"a.c": SMALL, "tmt.toml": "[c]\n", "other.toml": "[c]\n"})
            kind = row["Input"]
            original = proj / {"auto": "tmt.toml", "explicit": "other.toml"}.get(kind, "a.c")
            before = original.read_bytes()
            output = proj / "alias"
            if row["Path"] == "direct":
                output = original
            elif row["Path"] == "symlink":
                output.symlink_to(original)
            else:
                os.link(original, output)
            target = {"lines": ["--lines", "a.c:1"], "directory": ["."], "glob": ["*.c"],
                      "explicit": ["--config", original, "a.c"]}.get(kind, ["a.c"])
            res = self.run_tmtc(self.root, row["Command"], "--dir", proj, "--quiet", "--build-cmd", "touch built",
                                "--test-cmd", "true", row["Output"], output, *target)
            self.assertEqual(original.read_bytes(), before, res.stderr)
            self.assertFalse((proj / "built").exists(), res.stderr)
            self.assertEqual(res.returncode, 1, res.stderr)
            self.assertIn("same file", res.stderr)
            self.assertIn(row["Output"], res.stderr)
        self.each_row(table("output_inputs"), check)

    def test_report_redirected_to_source_by_build(self):
        proj = self.project("late", {"a.c": SMALL, "t.c": GapGate.WEAK})
        res = self.run_tmtc(proj, "analyze", "--json-out", "report", "--build-cmd",
                            "$CC a.c t.c -o t && ln -s a.c report", "--test-cmd", "./t", "a.c")
        self.assertEqual((proj / "a.c").read_text(), SMALL)
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn("same file", res.stderr)

    def check(self, i, row):
        proj = self.project(f"p{i}", {"a.c": SMALL, "t.c": GapGate.WEAK})
        (proj / "sub").mkdir()
        (proj / "here").symlink_to(".")
        kept = "# targeted-mutation-c baseline schema 2\n"
        if row["Exists"] == "yes":
            (proj / "file.x").write_text(kept)
        second = {"same": "file.x", "dot": "./file.x", "dotdot": "sub/../file.x", "absolute": str(proj / "file.x"),
                  "symlink": "link.x", "symlink_directory": "here/file.x", "hardlink": "hard.x", "letter_case": "FILE.X",
                  "other": "other.x"}[row["Path"]]
        if row["Path"] == "symlink":
            (proj / second).symlink_to("file.x")
        elif row["Path"] == "hardlink":
            os.link(proj / "file.x", proj / second)
        one = row["Path"] != "other"
        if row["Path"] == "letter_case":  # one file on most volumes of macOS, two elsewhere
            one = (proj / "A.C").exists() or (sys.platform == "darwin" and row["Exists"] == "no")
        if {row["First"], row["Second"]} == {"--baseline", "--write-baseline"}:
            one = False  # brings one baseline up to date
        first = "--out" if row["First"] == "baseline_out" else row["First"]
        command = {"source_only": ["analyze", "--source-only", "--mutators", "targeted"]}.get(row["Command"], [row["Command"]])
        run = [] if row["Command"] == "list" else ["--build-cmd", "$CC a.c t.c -o t && touch built", "--test-cmd", "./t"]
        before = sorted(p.name for p in proj.iterdir())
        res = self.run_tmtc(proj, *command, "--no-config", "--quiet", first, "file.x", row["Second"], second, *run, "a.c")
        shown = (res.returncode, res.stderr[-1500:])
        if not one:
            self.assertNotIn("name the same file", res.stderr, shown)
            return
        self.assertEqual(res.returncode, 1, shown)
        self.assertIn("name the same file", res.stderr, shown)
        for option in ("baseline --out" if row["First"] == "baseline_out" else row["First"], row["Second"]):
            self.assertIn(option, res.stderr, shown)
        self.assertEqual(sorted(p.name for p in proj.iterdir()), before)  # neither built nor written
        if row["Exists"] == "yes":
            self.assertEqual((proj / "file.x").read_text(), kept)

    def test_a_path_is_not_cut_short_nor_an_option(self):
        proj = self.project("p", {"a.c": SMALL})
        run = ["--no-config", "--build-cmd", "touch built", "--test-cmd", "true", "a.c"]
        jobs = [(command, option, value, says) for command, option in [("analyze", o) for o in self.OPTIONS] + [("baseline", "--out")]
                for value, says in (([], "requires a path"), (["--quiet"], "requires a path"), ([""], "requires a path"),
                                    (["--format=json"], "requires a path"), (["-j2"], "requires a path"), (["-q"], "requires a path"),
                                    (["--no-such=x"], "requires a path"), (["-"], "requires a path"),
                                    (["x" * 512], "the path exceeds the maximum length (511 bytes; got 512)"))]
        self.each_row([dict(zip(("command", "option", "value", "says"), job)) for job in jobs], lambda i, job: self.refused(
            proj, job["says"], job["command"], *run, job["option"], *job["value"]))
        glued = [{"option": f"{o}={v}"} for o in self.OPTIONS for v in ("", "--format=json", "-j2")]
        self.each_row(glued, lambda i, job: self.refused(proj, "requires a path", "analyze", *run, job["option"]))
        self.assertEqual([p.name for p in proj.iterdir()], ["a.c"])

    def test_a_file_named_like_an_option(self):
        proj = self.project("p", {"a.c": SMALL})
        res = self.run_tmtc(proj, "list", "--no-config", "--format", "json", "--out", "./-j2", "a.c")
        self.assertEqual((res.returncode, (proj / "-j2").exists()), (0, True), res.stderr[-600:])

    def test_outputs_that_become_one_during_the_run(self):
        """The build or the tests link a report to a file of the run, or of the user"""
        known = "# targeted-mutation-c baseline schema 2\n"
        jobs = [dict(zip(("first", "second", "link", "step"), (first, second, link, step)))
                for first in ("--checkpoint", "--baseline", "--write-baseline", "--json-out") for second in ("--out", "--sarif-out", "--emit-todos")
                for link, step in (("symlink", "build"), ("symlink", "test"), ("hardlink", "test"))]

        def check(i, job):
            proj = self.project(f"l{i}", {"a.c": SMALL, "t.c": GapGate.WEAK, "kept.x": known})
            if job["first"] == "--checkpoint":
                (proj / "kept.x").unlink()  # it is made by the run
            ln = "ln -sf kept.x new.x" if job["link"] == "symlink" else "{ test -e kept.x || : > kept.x; } && ln -f kept.x new.x"
            build = "$CC a.c t.c -o t" + (f" && {ln}" if job["step"] == "build" else "")
            test = "./t" + (f" && {ln}" if job["step"] == "test" else "")
            res = self.run_tmtc(proj, "analyze", "--no-config", "--quiet", "--format", "json", job["first"], "kept.x", job["second"], "new.x",
                                "--build-cmd", build, "--test-cmd", test, "a.c")
            shown = (res.returncode, res.stderr[-1500:])
            self.assertEqual(res.returncode, 1, shown)
            self.assertRegex(res.stderr, "name the same file '(new|kept).x'", shown)
            json.loads(res.stdout)  # the report is not lost
            kept = (proj / "kept.x").read_text() if (proj / "kept.x").exists() else ""
            self.assertEqual(kept, "" if job["first"] == "--checkpoint" else known, shown)

        self.each_row(jobs, check)

    def test_outputs_that_become_one_as_the_mutants_run(self):
        proj = self.project("p", {"a.c": SMALL, "t.c": GapGate.WEAK})
        res = self.run_tmtc(proj, "analyze", "--no-config", "--quiet", "--format", "json", "--checkpoint", "ck", "--json-out", "r.json",
                            "--build-cmd", "$CC a.c t.c -o t", "--test-cmd",
                            f"./t; r=$?; test -s '{proj}/ck' && ln -sf ck '{proj}/r.json'; exit $r", "--jobs", "1", "a.c")
        self.assertEqual(res.returncode, 1, res.stderr[-1500:])
        self.assertIn("since the run began, --checkpoint and --json-out name the same file", res.stderr)
        self.assertTrue((proj / "ck").read_text().startswith("FP2\t"))
        json.loads(res.stdout)

    def refused(self, proj, says, *args):
        res = self.run_tmtc(proj, *args)
        self.assertEqual(res.returncode, 1, res.stderr[-1500:])
        self.assertIn(says, res.stderr)

    def test_the_longest_path(self):
        proj = self.project("p", {"a.c": SMALL, "t.c": GapGate.WEAK})
        path = "./" * 253 + "b.tsv"
        self.assertEqual(len(path), 511)
        res = self.run_tmtc(proj, "baseline", "--quiet", "--build-cmd", "$CC a.c t.c -o t", "--test-cmd", "./t", "--out", path, "a.c")
        self.assertEqual((res.returncode, (proj / "b.tsv").exists()), (0, True), res.stderr[-600:])

    def test_list_does_not_go_with_another_command(self):
        proj = self.project("p", {"a.c": SMALL})
        for args in (["baseline", "--out", "b.tsv", "--list"], ["baseline", "--list", "--out", "b.tsv"], ["explain", "0123", "--list"]):
            with self.subTest(args=args):
                self.refused(proj, "--list", *args, "--no-config", "--build-cmd", "touch built", "--test-cmd", "true", "a.c")
                self.assertEqual([p.name for p in proj.iterdir()], ["a.c"])


class GapGate(Case):
    WEAK = "int small(int); int main(void) { return !(small(2) == 1 && small(4) == 0); }\n"
    FULL = ("int small(int); int main(void) { return !(small(2) == 1 && small(3) == 0 && small(4) == 0 && "
            "small(-9) == 1); }\n")
    FLAGS = {"none": [], "fail": ["--fail-on-gaps"], "no_fail": ["--no-fail-on-gaps"],
             "fail_then_no": ["--fail-on-gaps", "--no-fail-on-gaps"], "no_then_fail": ["--no-fail-on-gaps", "--fail-on-gaps"]}

    def test_table(self):
        self.each_row(table("gap_gate"), self.check)

    def check(self, i, row):
        outcome, command = row["Outcome"], row["Command"]
        proj = self.project(f"p{i}", {"a.c": SMALL, "t.c": self.FULL if outcome == "clean" else self.WEAK})
        written = proj / "baseline.tsv"
        common = ["--format", "json", "--quiet", "--build-cmd", "$CC a.c t.c -o t", "--test-cmd",
                  "false" if outcome == "error" else "./t", "a.c"]
        if row["Mode"] == "source_only":
            common += ["--source-only", "--mutators", "targeted"]
        if outcome == "suppressed":
            res = self.run_tmtc(proj, "baseline", "--out", "known.tsv", *common)
            self.assertEqual(res.returncode, 0, res.stderr)
            common += ["--baseline", "known.tsv"]
        elif outcome == "low_score":
            common += ["--min-score", "100"]
        elif outcome == "incomplete":
            common += ["--test-killed-exit", "7"]  # the tests fail with 1: no verdict
        args = {"analyze": ["analyze"], "write_baseline": ["analyze", "--write-baseline", written],
                "baseline": ["baseline", "--out", written]}[command]
        res = self.run_tmtc(proj, *args, *common, *self.FLAGS[row["Flags"]])
        shown = (res.returncode, res.stderr[-1500:], res.stdout[:1500])
        gate = {"none": command != "baseline", "fail": True, "no_fail": False, "fail_then_no": False,
                "no_then_fail": True}[row["Flags"]]
        want = {"clean": 0, "suppressed": 0, "gaps": 2 if gate else 0, "low_score": 2,
                "incomplete": 3 if command == "analyze" else 1, "error": 1}[outcome]
        self.assertEqual(res.returncode, want, shown)
        report = json.loads(res.stdout)  # `baseline --out` names the baseline, not the report
        gaps = [m["id"] for m in report["findings"] if m["verdict"].endswith("-gap") or m["verdict"] == "source-survivor"]
        if outcome != "error":
            self.assertEqual(bool(gaps), outcome != "clean", shown)
        complete = command != "analyze" and outcome not in ("incomplete", "error")
        self.assertEqual(written.exists(), complete, shown)
        if complete:
            lines = written.read_text().splitlines()
            self.assertEqual(lines[0], "# targeted-mutation-c baseline schema 2")
            self.assertEqual(sorted(line.split("\t")[1] for line in lines[1:]), sorted(gaps))

    def test_baseline_command_arguments(self):
        proj = self.project("p", {"a.c": SMALL, "t.c": self.WEAK, "notes.txt": "mine\n"})
        run = ["--build-cmd", "$CC a.c t.c -o t", "--test-cmd", "./t", "a.c"]
        for args, says in (([], "baseline requires --out <FILE>"),
                           (["--json-out", "x.json"], "baseline requires --out <FILE>"),
                           (["--out", "b.tsv", "--write-baseline", "c.tsv"], "cannot be combined with --write-baseline"),
                           (["--out", "b.tsv", "--baseline", "c.tsv"], "cannot be combined with --baseline"),
                           (["--out", "b.tsv", "--report-only"], "cannot be combined with --report-only"),
                           (["--out", "notes.txt"], "notes.txt"),
                           (["--out", "b.tsv", "--no-fail-on-gaps=1"], "does not take a value")):
            with self.subTest(args=args):
                res = self.run_tmtc(proj, "baseline", *args, *run)
                self.assertEqual(res.returncode, 1, res.stderr)
                self.assertIn(says, res.stderr)
                self.assertFalse((proj / "t").exists())  # refused before the build
        self.assertEqual((proj / "notes.txt").read_text(), "mine\n")
        self.assertFalse((proj / "b.tsv").exists() or (proj / "c.tsv").exists())


class ConfigSections(Case):
    def test_table(self):
        self.each_row(table("config_sections"), self.check)

    def check(self, i, row):
        tool, kind = row["Tool"], row["Section"]
        header = {"none": "", "own": "[c]", "own_spaced": "  [ c ]  # ours", "own_nested": "[c.more]", "own_array": "[[c]]",
                  "foreign": f"[{tool}]", "foreign_nested": f"[{tool}.more]  # theirs", "foreign_array": f"[[{tool}.more]]",
                  "foreign_quoted": f"[ {tool} . \"a.b]\" . '#c' ]", "end_dot": f"[{tool}.]", "two_dots": f"[{tool}..more]",
                  "two_words": f"[{tool}.more words]",
                  "unknown": "[tool]", "malformed": f"[{tool}"}[kind]
        body = {"key": 'include = "b.c"', "unknown_key": 'what = "x"', "bad_value": 'jobs = "many"',
                "header_in_array": 'include = [\n["b.c"],\n[c]\n]', "header_in_string": 'text = """\n[c]\ninclude = "b.c"\n"""',
                "four_quotes": 'x = ["""a"""", "b"]', "five_quotes": "x = ['''a''''']",
                "unclosed": "list = ["}[row["Body"]]
        after = {"none": "", "own": '[c]\ninclude = "d.c"', "unknown": "[other]", "foreign": '[go]\ninclude = "b.c"'}[row["After"]]
        top = 'include = "a.c"' if row["Top"] == "key" else ""
        proj = self.project(f"p{i}", {"tmt.toml": "\n".join(t for t in (top, header, body, after) if t) + "\n",
                                      **{f"{n}.c": f"int {n}(int a) {{ return a < 3; }}\n" for n in "abd"}})
        res = self.run_tmtc(proj, "list", "--format", "json", "--quiet")
        reads = kind in ("none", "own", "own_spaced")
        skips = kind.startswith("foreign")
        files = ({"a.c"} if top else set()) | ({"d.c"} if row["After"] == "own" else set())
        if reads and row["Body"] == "key":
            files.add("b.c")
        ok = (skips and row["Body"] != "unclosed") or (reads and row["Body"] == "key")
        shown = ((proj / "tmt.toml").read_text(), res.returncode, res.stderr, res.stdout[:600])
        if not ok or row["After"] == "unknown":
            self.assertEqual(res.returncode, 1, shown)
            self.assertRegex(res.stderr, r"tmt\.toml:\d+: ", shown)
            if not reads and not skips:
                self.assertIn("unknown section", res.stderr, shown)
            elif skips and row["Body"] == "unclosed":
                self.assertIn("not closed", res.stderr, shown)
            return
        self.assertEqual(res.returncode, 0, shown)
        self.assertEqual({m["file"] for m in json.loads(res.stdout)["findings"]}, files or {"a.c", "b.c", "d.c"}, shown)

    def test_values_that_end_late(self):
        """Quotes, brackets and escapes in a skipped section do not hide the [c] after it"""
        for i, value in enumerate(('"a\\"b[" # [', "'\\'", '"""a""\\""""', "'''it's [ '''", '"#["', '{ a = [1, 2], b = "]" }',
                                   '""', "''", '"""\n\\"""[\n"""', "[ # ]\n1, # [\n]",
                                   '["""a"""", "b"]', '["""a"""""]', "['''a'''']", "['''a''''', \"[\"]", '["""\na"" """"\n]',
                                   '["""a\\""""", 1]',
                                   "'open", '"open', '"""a""""', "'''a''''", '""""a"""', "''''a'''", '["#", 1]', "['\\', 1]", "'a' # it's [")):
            with self.subTest(value=value):
                proj = self.project(f"v{i}", {"tmt.toml": f'[rust]\nx = {value}\n[c]\ninclude = "b.c"\n',
                                              **{f"{n}.c": f"int {n}(int a) {{ return a < 3; }}\n" for n in "ab"}})
                res = self.run_tmtc(proj, "list", "--format", "json", "--quiet")
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual({m["file"] for m in json.loads(res.stdout)["findings"]}, {"b.c"})

    def test_names_of_toml(self):
        """Names TOML allows below the section of another tool"""
        for i, header in enumerate(('[rust."a.b"]', "[rust.'a b']", '[rust."a\\"]b"]', '[rust."\\u0041\\U00000042\\x43"]', "[ go . build ]",
                                    '[go.\t"x"\t.y]', "[[ts.a-b_c.0]]", "[[ ts ]]", '[python.""]', "[rust.'\\']", '[rust."#"] # [c]', '["rust"]', "['go']",
                                    '["rust".build]', "[[ 'python' . x ]]", '["r\\u0075st"]', '["\\x67\\U0000006f"]', '[rust."\\uD7FF\\uE000"]',
                                    '[rust."\\U0010FFFF"]')):
            with self.subTest(header=header):
                proj = self.project(f"n{i}", {"tmt.toml": f'{header}\nx = 1\n[c]\ninclude = "b.c"\n',
                                              **{f"{n}.c": f"int {n}(int a) {{ return a < 3; }}\n" for n in "ab"}})
                res = self.run_tmtc(proj, "list", "--format", "json", "--quiet")
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual({m["file"] for m in json.loads(res.stdout)["findings"]}, {"b.c"})

    def test_own_section_in_quotes(self):
        for i, header in enumerate(('["c"]', "[ 'c' ]", '["\\u0063"]', '["\\x63"]')):
            with self.subTest(header=header):
                proj = self.project(f"o{i}", {"tmt.toml": f'{header}\ninclude = "b.c"\n',
                                              **{f"{n}.c": f"int {n}(int a) {{ return a < 3; }}\n" for n in "ab"}})
                res = self.run_tmtc(proj, "list", "--format", "json", "--quiet")
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual({m["file"] for m in json.loads(res.stdout)["findings"]}, {"b.c"})

    def test_malformed(self):
        """A header that does not parse, or a value that never ends, is an error that names its line"""
        for i, (text, line) in enumerate((("[", 2), ("[]", 2), ("[ ]", 2), ("[[]]", 2), ("[rust", 2), ("[[rust]", 2), ("[rust]]", 2),
                                          ("[rust][go]", 2), ("[rust.a", 2), ("[[rust.a]", 2), ("[rust.a[b]", 2), ("[rust.a]b]", 2), ("[ru[st]", 2), ("[rust] x", 2), ("[Rust]", 2), ('["Rust"]', 2), ('["rust]', 2), ('["c".more]', 2),
                                          ("[['c']]", 2), ('["cc"]', 2), ('[""]', 2), ('["\\u0163"]', 2), ('["kotlin2"]', 2),
                                          ('[rust."\\uD800"]', 2), ('[rust."\\udfff"]', 2), ('[rust."\\U00110000"]', 2),
                                          ('[rust."\\UFFFFFFFF"]', 2), ('[rust."\\U0000D800"]', 2),
                                          ("[c]]", 2), ("[c d]", 2),
                                          ("[rust.]", 2), ("[.rust]", 2), ("[go..build]", 2), ("[go. .build]", 2), ("[python.bad name]", 2),
                                          ("[python bad]", 2), ("[[ts.a.]]", 2), ("[[ts].a]", 2), ('[rust."a]', 2), ("[rust.'a]", 2),
                                          ('[rust."a"b]', 2), ('[rust.a"b"]', 2), ('[rust."\\q"]', 2), ('[rust."\\u12"]', 2), ("[rust.é]", 2),
                                          ("[rust.a/b]", 2), ("[go]\n\n[rust]\nx = \"\"\"\n[c]\n", 4),
                                          ("[go]\n\n[rust]\nx = [\n[c]\n", 4), ("[go]\n\n[rust]\nx = '''", 4))):
            with self.subTest(text=text):
                proj = self.project(f"m{i}", {"tmt.toml": "jobs = 1\n" + text + "\n", "a.c": SMALL})
                res = self.run_tmtc(proj, "list", "--format", "json", "--quiet")
                self.assertEqual(res.returncode, 1, res.stderr)
                self.assertIn(f"tmt.toml:{line}: ", res.stderr)
                self.assertIn("not closed" if line == 4 else "unknown section", res.stderr)


if __name__ == "__main__":
    unittest.main()
