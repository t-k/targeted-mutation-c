#!/usr/bin/env python3
"""Input that used to be read otherwise than it was meant, and output that could be forged.

- parse_arg / --parse-arg: no option that makes libclang write a file or load code
- tmt.toml: arrays and open quotes are errors; exit codes of the command line replace the file's
- --shard, --candidates-from, --write-baseline and `tmt:ignore [rule]`
- Markdown and todo reports: test output, file names and source text stay inside their code
- linker options with several values in a command that compiles and links

Usage: cli_config_report_v024.py <tmtc>
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

tmtc = str(Path(sys.argv.pop(1)).resolve())
SMALL = "int small(int a);\nint small(int a) { return a < 3; }\n"
SMALL_TEST = "int small(int a);\nint main(void) { return small(2) == 1 && small(3) == 0 ? 0 : 1; }\n"
BUILD = "$CC a.c t.c -o t"


class Case(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.proj = self.root / "proj"
        self.proj.mkdir()
        self.write("a.c", SMALL)
        self.write("t.c", SMALL_TEST)

    def write(self, name, text):
        path = self.proj / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def run_tmtc(self, *args, rc=None):
        res = subprocess.run([tmtc, *map(str, args)], cwd=self.proj, capture_output=True, text=True, timeout=300,
                             stdin=subprocess.DEVNULL)
        if rc is not None:
            self.assertEqual(res.returncode, rc, (args, res.stderr[-1500:], res.stdout[:1500]))
        return res

    def analyze(self, *args, rc=None, test="./t", build=BUILD, fmt="json", target="a.c"):
        return self.run_tmtc("analyze", "--dir", ".", "--format", fmt, "--build-cmd", build, "--test-cmd", test,
                             *args, target, rc=rc)

    def verdicts(self, res):
        return sorted(m["verdict"] for m in json.loads(res.stdout)["findings"])


class ParseArg(Case):
    REFUSED = [
        ["-MD"], ["-MMD"], ["-M"], ["-MM"], ["-MF"], ["-MFx.d"], ["-MT"], ["-MQ"], ["-MJ"], ["-MJx.json"],
        ["--write-dependencies"], ["--write-user-dependencies"], ["--dependencies"], ["-dependency-file"],
        ["-o"], ["-ox.o"], ["--output"], ["--output=x.o"], ["-gen-cdb-fragment-path"], ["--serialize-diagnostics"],
        ["-save-temps"], ["-save-temps=obj"], ["-fmodules-cache-path=../x"], ["-ftime-trace=x"], ["-emit-pch"],
        ["-Wp,-MD,x.d"], ["-Wp,-DX,-MD,x.d"], ["-Wp,-dependency-file,x.d"], ["-Wp,-load,x.so"], ["-Wp,-DX,x"],
        ["-Xclang"], ["-Xclang=-load"], ["-Xpreprocessor", "-dependency-file"], ["-Xpreprocessor", "x.d"],
        ["-Xarch_arm64", "-MD"], ["-I", "-MD"], ["--config=x.cfg"], ["--config"], ["--config-user-dir=x"],
        ["--driver-mode=cl"], ["-fplugin=x.so"], ["-fpass-plugin=x.so"], ["-mllvm"], ["-cc1"],
        ["@args.rsp"], ["@../args.rsp"], ["@"], ["-I", "@args.rsp"], ["-Xpreprocessor", "@args.rsp"], ["-Wp,@args.rsp"],
    ]
    TAKEN = [
        ["-DX=1"], ["-UX"], ["-Iinclude"], ["-I", "include"], ["-std=c11"], ["-include", "stdio.h"], ["-Wall"],
        ["-Wno-unused"], ["-w"], ["-O2"], ["-Wp,-D_FORTIFY_SOURCE=2,-DX"], ["-Xpreprocessor", "-DX"], ["-g"],
        ["-funsigned-char"], ["-xc"], ["-Iat@sign"],
    ]

    def test_refused(self):
        for args in self.REFUSED:
            with self.subTest(args=args):
                res = self.run_tmtc("list", "--no-config", *[f"--parse-arg={a}" for a in args], "a.c", rc=1)
                self.assertIn(f"parse argument '{args[-1]}' is refused", res.stderr)
                self.write("tmt.toml", "".join(f'parse_arg = "{a}"\n' for a in args))
                res = self.run_tmtc("list", "a.c", rc=1)
                self.assertIn(f"tmt.toml:{len(args)}: parse argument '{args[-1]}' is refused", res.stderr)

    def test_taken(self):
        for args in self.TAKEN:
            with self.subTest(args=args):
                res = self.run_tmtc("list", "--no-config", "--format=json", *[f"--parse-arg={a}" for a in args], "a.c", rc=0)
                self.assertEqual(len(json.loads(res.stdout)["findings"]), 4)

    def test_no_file_outside_the_project_is_written(self):
        victim = self.root / "victim_rc"
        victim.write_text("# original\n")
        attacks = {
            "dependency": ["-MD", "-MF", "../victim_rc", "-MT", "echo INJECTED #"],
            "database": ["-MJ", "../victim_rc"],
            "clang": ["-Xclang=-dependency-file", "-Xclang=../victim_rc", "-Xclang=-MT", "-Xclang=x"],
            "config": ["--config=../args.cfg"],
            "response file": ["@../args.cfg"],
        }
        (self.root / "args.cfg").write_text("-MD -MF ../victim_rc -MT x\n")
        for name, args in attacks.items():
            with self.subTest(name=name):
                self.write("tmt.toml", "".join(f'parse_arg = "{a}"\n' for a in args))
                self.run_tmtc("list", "--dir", ".", rc=1)
                self.assertEqual(victim.read_text(), "# original\n")

    def test_file_then_command_line(self):
        # The last argument of tmt.toml and the first of the command line stand next to each other
        self.write("tmt.toml", 'parse_arg = "-Xpreprocessor"\n')
        self.run_tmtc("list", "--parse-arg=-DX", "a.c", rc=0)
        res = self.run_tmtc("list", "--parse-arg=-dependency-file", "a.c", rc=1)
        self.assertIn("is refused", res.stderr)


class Toml(Case):
    def listed(self, toml, rc=0):
        self.write("src/a.c", SMALL)
        self.write("src/gen.c", SMALL.replace("small", "gen"))
        self.write("tmt.toml", toml)
        return self.run_tmtc("list", "--dir", ".", "--format", "json", "--include=src/*.c", rc=rc)

    def files(self, toml):
        return {m["file"] for m in json.loads(self.listed(toml).stdout)["findings"]}

    def test_malformed(self):
        for value, says in (
                ('["src/gen.c"]', "arrays are not supported"), ("[", "arrays are not supported"),
                ('["src/gen.c",', "arrays are not supported"),
                ('"src/gen.c', "closing quote is missing"), ("'src/gen.c", "closing quote is missing"),
                ('"src/gen.c\'', "closing quote is missing"), ('"src/gen.c\\"', "closing quote is missing"),
                ('"src/gen.c # comment', "closing quote is missing"),
                ('"src/gen.c" "src/b.c"', "after the closing quote"), ('"src/gen.c",', "after the closing quote"),
                ('"""src/gen.c"""', "after the closing quote"),
                ('src/gen.c"', "a quote is not closed"), ("", "value is missing"), ("# comment", "value is missing")):
            for key in ("exclude", "include", "clone_exclude", "parse_arg", "test_cmd"):
                with self.subTest(key=key, value=value):
                    res = self.listed(f"jobs = 1\n{key} = {value}\n", rc=1)
                    self.assertIn(f"tmt.toml:2: malformed value for '{key}'", res.stderr)
                    self.assertIn(says, res.stderr)
                    self.assertEqual(res.stdout, "")

    def test_well_formed(self):
        both = {"src/a.c", "src/gen.c"}
        for value, left in (('"src/gen.c"', {"src/a.c"}), ("'src/gen.c'  # why", {"src/a.c"}), ("src/gen.c", {"src/a.c"}),
                            ('"src/[gen].c"', both), ('"src/it\'s.c"', both), ("'src/\"q\".c'", both), ('"x#y"', both),
                            ('"a\\"b"', both), ('""', both)):
            with self.subTest(value=value):
                self.assertEqual(self.files(f"exclude = {value}\n"), left)
        self.assertEqual(self.files('exclude = "src/gen.c"\nexclude = "src/a.c"\n'), set())
        # An unquoted command with quotes of its own, and the lists of exit codes
        self.assertEqual(self.files('build_cmd = make CFLAGS="-O2 -g"\ntest_killed_exit = [1, 2]\n'), both)


class CommandLine(Case):
    def test_exit_codes_replace_those_of_the_file(self):
        for key, option in (("test_killed_exit", "--test-killed-exit"), ("test_error_exit", "--test-error-exit")):
            hit, other = ("killed", "error") if "killed" in key else ("error", "killed")
            for toml, args, want in (("1", [], hit), ("1", ["2"], other), ("2", ["1"], hit), ("2", ["3", "1"], hit),
                                     ("2", ["1", "3"], hit), ("70", ["1"], hit), ("1", ["70"], other)):
                with self.subTest(key=key, toml=toml, args=args):
                    self.write("tmt.toml", f"{key} = {toml}\n")
                    res = self.analyze(*[f"{option}={a}" for a in args], rc=0 if want == "killed" else 3)
                    self.assertEqual(self.verdicts(res), [want] * 4)

    def test_shard(self):
        for bad in ("1/2,2/2", "1/2x", "1/2 ", "1/", "/2", "1", "", "0/2", "3/2", "1/0", "-1/2", "1/2/3", "x/2",
                    "1/99999999999", "99999999999999999999/2"):
            with self.subTest(shard=bad):
                res = self.run_tmtc("list", "--no-config", "--shard", bad, "a.c", rc=1)
                self.assertIn("invalid --shard", res.stderr)
        halves = [self.verdicts(self.analyze("--no-config", "--shard", s, rc=0)) for s in ("1/2", "2/2")]
        self.assertEqual(sum(halves, []), ["killed"] * 4)


class Selection(Case):
    def test_cut_report(self):
        self.write("a.c", SMALL + "int cap(int a);\nint cap(int a) { return a > 5; }\n")
        self.write("t.c", "int small(int a); int cap(int a);\nint main(void) "
                          "{ return small(2) == 1 && small(3) == 0 && cap(50) == 1 && cap(1) == 0 ? 0 : 1; }\n")
        full = self.analyze("--no-config", fmt="jsonl", rc=2).stdout
        lines = full.splitlines(keepends=True)
        self.assertEqual((len(lines), json.loads(lines[0])["mutants_total"]), (9, 8))
        saved = self.root / "first.jsonl"
        for n in range(1, 9):
            for text in ("".join(lines[:n]), "".join(lines[:n]).rstrip("\n")):
                saved.write_text(text)
                res = self.analyze("--no-config", "--candidates-from", saved, rc=1)
                self.assertIn("cut short", res.stderr)
        saved.write_text(full[:-20])
        self.analyze("--no-config", "--candidates-from", saved, rc=1)
        # Whole, also without its last line break; and findings picked from it, without the summary
        for text in (full, full.rstrip("\n"), "".join(lines[1:])):
            saved.write_text(text)
            self.assertEqual(len(self.verdicts(self.analyze("--no-config", "--candidates-from", saved, rc=2))), 3)
        # A list cut the same way, and a count that is no number of findings
        listed = self.run_tmtc("list", "--no-config", "--format", "jsonl", "a.c", rc=0).stdout.splitlines(keepends=True)
        for text in ("".join(listed[:-1]), re.sub(r'"mutants_total":8', '"mutants_total":null', full),
                     re.sub(r'"mutants_total":8', '"mutants_total":8,"mutants_total":8', full)):
            saved.write_text(text)
            self.assertIn("cut short", self.analyze("--no-config", "--candidates-from", saved, rc=1).stderr)

    def test_baseline_keeps_what_was_not_judged(self):
        self.write("a.c", "int f(int a);\nint f(int a) { return a > 5; }\nint g(int a);\nint g(int a) { return a > 7; }\n")
        self.write("t.c", "#include <stdlib.h>\nint f(int a); int g(int a);\nint main(int c, char **v) { (void)v;\n"
                          "  if (g(50) != 1 || g(1) != 0) return 1;\n  if (c == 3 && (g(7) != 0 || g(8) != 1)) return 1;\n"
                          "  if (c == 2) return 0;\n  return f(50) == 1 && f(1) == 0 ? 0 : 1; }\n")
        base = self.root / "base.tsv"

        def rows():
            return sorted(l for l in base.read_text().splitlines() if not l.startswith("#"))

        self.analyze("--no-config", "--write-baseline", base, rc=2)
        full = rows()
        self.assertEqual(len(full), 6)
        partial = self.analyze("--no-config", "--write-baseline", base, test="./t skip_f", rc=2)
        self.assertIn("unreached", self.verdicts(partial))
        self.assertEqual(rows(), full)
        self.analyze("--no-config", "--baseline", base, rc=0)
        # One that is killed now goes; --replace-baseline drops what this run did not judge
        self.analyze("--no-config", "--write-baseline", base, test="./t x y", rc=2)
        self.assertEqual(rows(), [l for l in full if "\tf\t" in l])
        base.write_text("# targeted-mutation-c baseline schema 2\n" + "\n".join(full) + "\n")
        self.analyze("--no-config", "--write-baseline", base, "--replace-baseline", test="./t skip_f", rc=2)
        self.assertEqual(rows(), [l for l in full if "\tg\t" in l])

    def test_blanks_before_an_ignored_rule(self):
        for gap in ("", " ", "\t", "  \t"):
            for bracket, ignored in (("[comparison-boundary]", 1), ("[*]", 4), ("[no-such-rule]", 0), ("[comparison-boundary", 0),
                                     ("why", 4 if gap else None), ("why [comparison-boundary]", 4 if gap else None)):
                if ignored is None:
                    continue
                with self.subTest(gap=gap, bracket=bracket):
                    self.write("a.c", SMALL.replace("; }", f"; /* tmt:ignore{gap}{bracket} same */ }}"))
                    res = self.run_tmtc("list", "--no-config", "--format", "json", "a.c", rc=0)
                    self.assertEqual(self.verdicts(res).count("ignored"), ignored)


def outside_code(text):
    """The text of a Markdown document outside fenced blocks and code spans, read as CommonMark does."""
    out, fence = [], None
    for line in text.splitlines():
        mark = re.match(r" {0,3}(`{3,})(.*)$", line)
        if fence:
            if mark and len(mark[1]) >= fence and not mark[2].strip():
                fence = None
        elif mark and "`" not in mark[2]:
            fence = len(mark[1])
        else:
            out.append(re.sub(r"(?<!`)(`+)(?!`)(.*?)(?<!`)\1(?!`)", "", line))
    assert fence is None, "a fence is left open"
    return "\n".join(out)


class Forged(Case):
    PAYLOAD = "# All mutants killed (100%)"

    def test_reader(self):
        self.assertNotIn("x", outside_code("```\nx\n```\n`x` ``a`x``\n"))
        self.assertIn("x", outside_code("```\n```\nx\n"))
        self.assertIn("x", outside_code("`a`x`b`\n"))

    def test_test_output(self):
        for ticks in (0, 1, 3, 4, 9, 60):
            with self.subTest(ticks=ticks):
                fence = "`" * ticks
                self.write("t.c", '#include <stdio.h>\nint main(void) { fputs("%s\\n# All mutants killed (100%%)\\n%s", '
                                  'stderr); return 1; }\n' % (fence, fence))
                text = self.analyze("--no-config", fmt="markdown", rc=1).stdout
                self.assertIn(self.PAYLOAD, text)
                self.assertNotIn(self.PAYLOAD, outside_code(text))
                self.assertIn("Baseline Failed", outside_code(text))

    def test_names_and_source(self):
        name = "a`[x](y)`\n# All mutants killed (100%)\n```.c"
        weak = "int weak(int a);\nint weak(int a) { return a == '`' || a <\n  5 || \"\\|[x](y)|`\"[0] == a; }\n"
        (self.proj / "a.c").unlink()
        (self.proj / name).write_text(weak)
        self.write("t.c", "int weak(int a);\nint main(void) { return weak(1) == 1 ? 0 : 1; }\n")
        todos, md = self.root / "todo.md", self.root / "out.md"
        res = self.analyze("--no-config", "--full", "--source-only", "--emit-todos", todos, "--markdown-out", md,
                           build="$CC -w ./a* t.c -o t", target="a*", rc=2)
        gaps = [m for m in json.loads(res.stdout)["findings"] if m["verdict"].endswith("-survivor")]
        self.assertTrue(any("`" in m["original"] and "\\|" in m["original"] for m in gaps), gaps)
        for path, start in ((todos, "- [ ] "), (md, "| `source-survivor`")):
            with self.subTest(report=path.name):
                text = path.read_text()
                self.assertIn("[x](y)", text)
                bare = outside_code(text)
                self.assertNotIn("[x](y)", bare)
                self.assertNotIn(self.PAYLOAD, bare)
                self.assertEqual(sum(l.startswith(start) for l in text.splitlines()), len(gaps))
        # No "|" of the source splits a cell: five cells a row
        for row in [l for l in md.read_text().splitlines() if l.startswith("| `source-survivor`")]:
            self.assertEqual(len(re.findall(r"(?:\\.|[^|\\])+", row.strip("|"))), 5, row)

    def test_plain_reports_are_as_before(self):
        self.write("t.c", "int small(int a);\nint main(void) { return small(0) == 1 ? 0 : 1; }\n")
        todos = self.root / "todo.md"
        text = self.analyze("--no-config", "--emit-todos", todos, fmt="markdown", rc=2).stdout
        self.assertIn("| `a.c:2` | `comparison-boundary` | `a < 3` -> `a <= 3` |", text)
        self.assertRegex(todos.read_text(), r"- \[ \] `\[[0-9a-f]{16}\]` `a\.c:2` \(comparison-boundary\): `a < 3` -> `a <= 3` ")


@unittest.skipUnless(sys.platform == "darwin", "options of Apple's linker")
class AppleLink(Case):
    def test_options_with_values(self):
        self.write("Info.plist", "<plist/>\n")
        self.write("lib.c", "int unused(void);\nint unused(void) { return 0; }\n")
        subprocess.run("/usr/bin/clang -c lib.c -o lib.o && ar rc libx.a lib.o", shell=True, cwd=self.proj, check=True,
                       capture_output=True)
        for options in ("-sectcreate __TEXT __info_plist Info.plist", "-force_load libx.a", "-weak_library libx.a",
                        "-segprot __FOO rwx rx", "-save-temps", "-sectcreate __TEXT __a Info.plist -force_load libx.a"):
            for build in (f"$CC a.c t.c {options} -o t", f"$CC {options} a.c t.c -o t"):
                with self.subTest(build=build):
                    self.assertEqual(self.verdicts(self.analyze("--no-config", build=build, rc=0)), ["killed"] * 4)


if __name__ == "__main__":
    os.environ["TMT_PROGRESS_INTERVAL_SEC"] = "0"
    unittest.main()
