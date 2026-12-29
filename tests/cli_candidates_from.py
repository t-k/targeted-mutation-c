#!/usr/bin/env python3
"""--candidates-from and --candidate select the mutants to judge again; a target that signals is named.

Usage: cli_candidates_from.py <tmtc> <candidates_from.tsv>
"""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

tmtc = str(Path(sys.argv.pop(1)).resolve())
table = Path(sys.argv.pop(1)).resolve()
FUNCTIONS = 300
STALE = "0" * 16
SETTLED = ("killed", "ignored", "non-viable")


def run(root, *args, **kwargs):
    return subprocess.run([tmtc, *args], cwd=root, text=True, capture_output=True, timeout=600, **kwargs)


class Candidates(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.tmp.name)
        cls.proj = cls.root / "proj"
        cls.proj.mkdir()
        # few.c: one mutant the weak test kills, survivors, and one function it never calls
        (cls.proj / "few.c").write_text(
            "int hit(int a) { return a < 3; }\nint weak(int a) { return a < 5; }\nint never(int a) { return a < 7; }\n")
        (cls.proj / "few_test.c").write_text(
            "int hit(int); int weak(int); int never(int);\n"
            "int main(int argc, char **argv) { (void)argv; int r = !hit(2) || hit(3) || !weak(1);\n"
            "  if (argc > 1) r = r || weak(5) || !weak(4) || never(7) || !never(6);\n  return r; }\n")
        many = "".join(f"int f{i}(int a) {{ return a < {i + 3}; }}\n" for i in range(FUNCTIONS))
        calls = "".join(f"  if (!f{i}(0)) return 1;\n" for i in range(FUNCTIONS))
        protos = "".join(f"int f{i}(int);\n" for i in range(FUNCTIONS))
        (cls.proj / "many.c").write_text(many)
        (cls.proj / "many_test.c").write_text(f"{protos}int main(void) {{\n{calls}  return 0;\n}}\n")
        cls.reports = {}
        for fmt in ("json", "jsonl"):
            first = cls.analyze("few", "--format", fmt, "--out", str(cls.root / f"first.{fmt}"))
            assert first.returncode in (0, 2), first
            cls.reports[fmt] = (cls.root / f"first.{fmt}").read_text()
        cls.first = json.loads(cls.reports["json"])["findings"]
        cls.killed = {m["id"] for m in cls.first if m["verdict"] in SETTLED}
        cls.open = {m["id"] for m in cls.first} - cls.killed
        verdicts = {m["verdict"] for m in cls.first}
        assert cls.killed and "unreached" in verdicts and len(verdicts) > 2, cls.first

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def analyze(cls, name, *options, test=None, **kwargs):
        return run(cls.root, "analyze", "--dir", "proj", "--no-config", "--build-cmd",
                   f"$CC -std=c11 {name}.c {name}_test.c -o {name}", "--test-cmd", test or f"./{name}",
                   *options, f"{name}.c", **kwargs)

    def judged(self, result):
        self.assertIn(result.returncode, (3,) if "were not judged" in result.stderr else (0, 2), (result.stderr[-1500:], result.stdout[:500]))
        return {m["id"]: m["verdict"] for m in json.loads(result.stdout)["findings"]}

    def refused(self, *options, says):
        result = self.analyze("few", "--format", "json", *options)
        self.assertEqual(result.returncode, 1, result)
        self.assertEqual(result.stdout, "", result)
        for text in says:
            self.assertIn(text, result.stderr)

    def write(self, text, name="ids"):
        path = self.root / name
        path.write_bytes(text if isinstance(text, bytes) else text.encode())
        return str(path)

    def test_table(self):
        with table.open() as f:
            rows = list(csv.DictReader(f, delimiter="\t"))
        self.assertGreater(len(rows), 8)
        for row in rows:
            with self.subTest(row=row):
                ids = sorted(self.open)
                stale = row["Stale"] == "yes"
                repeat = 300 if row["Lines"] == "over256" else 1
                options, want, named = [], set(), 0
                if row["Format"] != "none":
                    want |= self.open
                    if row["Format"] == "text":
                        lines = (ids * repeat)[:max(len(ids), repeat)] + ([STALE] if stale else [])
                        text = "# left open\n\n" + "".join(f"  {i}\r\n" for i in lines)
                        named = len(lines)
                    else:
                        text = self.reports[row["Format"]]
                        if stale:  # the report of a source that has changed since
                            text = text.replace(ids[0], STALE)
                            want.discard(ids[0])
                        named = len(ids)
                    options += ["--candidates-from", self.write(text)]
                if row["Prefixes"] == "one":
                    extra = [sorted(self.killed)[0][:12]] * (repeat if row["Format"] == "none" else 1)
                    if stale and row["Format"] == "none":
                        extra.append(STALE)
                    for prefix in extra:
                        options += ["--candidate", prefix]
                    want.add(sorted(self.killed)[0])
                    named += len(extra)
                if row["Quiet"] == "yes":
                    options.append("--quiet")
                kwargs = {}
                if row["Channel"] == "pipe":
                    options[options.index("--candidates-from") + 1] = "/dev/stdin"
                    kwargs["input"] = text
                result = self.analyze("few", "--format", "json", *options, test="./few all", **kwargs)
                self.assertEqual(result.returncode, 3 if stale else 0, result.stderr)
                self.assertEqual(json.loads(result.stdout)["summary"]["score"], None if stale else 100)
                found = self.judged(result)
                self.assertEqual(set(found), want)
                self.assertEqual(set(found.values()), {"killed"})
                warning = f"1 of {named} candidates matched no mutant in this run (first: {STALE})"
                self.assertEqual(warning in result.stderr, stale and row["Quiet"] == "no", result.stderr)
                self.assertEqual("matched no mutant" in result.stderr, stale and row["Quiet"] == "no", result.stderr)

    def test_listed_candidates_must_all_be_judged(self):
        listed = run(self.root, "--list", "--dir", "proj", "--no-config", "--format", "json", "few.c")
        self.assertEqual(listed.returncode, 0, listed.stderr)
        rows = json.loads(listed.stdout)["findings"]
        ids = [m["id"] for line, n in [(1, 3), (3, 2)] for m in [r for r in rows if r["line"] == line][:n]]
        self.assertEqual(len(set(ids)), 5)
        args = ["--quiet", "--format=json", "--no-fail-on-gaps", *["--candidate=" + i for i in ids]]
        complete = self.analyze("few", *args, test="./few all")
        self.assertEqual(complete.returncode, 0, complete.stderr)
        self.assertEqual(self.judged(complete), dict.fromkeys(ids, "killed"))
        for scope in [(), ("--lines", "few.c:1")]:
            with self.subTest(scope=scope):
                got = self.analyze("few", *args, *scope)
                summary = json.loads(got.stdout)["summary"]
                self.assertEqual(got.returncode, 3, (summary, got.stderr))
                self.assertIn("were not judged", got.stderr)
                self.assertEqual(summary["killed"], 3)
                self.assertEqual(summary["incomplete"], 2)
                self.assertIsNone(summary["score"])
                self.assertEqual(summary["unreached"], 0 if scope else 2)

    def test_header_candidate_does_not_compile(self):
        header = self.proj / "check.h"
        header.write_text("int hit(int a) { return a < 3; }\nint other(int a) { return a < 7; }\n")
        args = ["--dir", "proj", "--no-config", "--source-only", "--format=json", "--rule", "comparison-boundary", "check.h"]
        listed = run(self.root, "--list", *args)
        self.assertEqual(listed.returncode, 0, listed.stderr)
        ids = [m["id"] for m in json.loads(listed.stdout)["findings"]]
        self.assertEqual(len(ids), 2)
        got = run(self.root, "analyze", *args, *["--candidate=" + i for i in ids],
                  "--build-cmd", "! grep -q 'other.*<=' check.h", "--test-cmd", "! grep -q 'hit.*<=' check.h")
        self.assertEqual(got.returncode, 3, got)
        self.assertEqual(self.judged(got), dict(zip(ids, ["killed", "non-viable"])))
        self.assertIsNone(json.loads(got.stdout)["summary"]["score"])

    def test_more_than_256_different(self):
        first = self.analyze("many", "--deterministic", "--format", "json")
        left = {i: v for i, v in self.judged(first).items() if v not in SETTLED}
        self.assertGreater(len(left), 256)
        again = self.analyze("many", "--deterministic", "--format", "json", "--candidates-from", self.write(first.stdout))
        self.assertEqual(self.judged(again), left)
        self.assertNotIn("matched no mutant", again.stderr)

    def test_list_report(self):
        profile = ("--source-only", "--mutators", "targeted", "--format", "json")
        listed = run(self.root, "list", "--dir", "proj", "--no-config", *profile, "--lines", "few.c:1", "few.c")
        self.assertEqual(listed.returncode, 0, listed.stderr)
        findings = json.loads(listed.stdout)["findings"]
        self.assertEqual({m["verdict"] for m in findings}, {"unknown"})
        self.assertEqual({m["line"] for m in findings}, {1})
        result = self.analyze("few", *profile, "--candidates-from", self.write(listed.stdout))
        self.assertEqual(set(self.judged(result)), {m["id"] for m in findings})

    def test_verdicts(self):
        # Only a kill, an ignore and a mutant that does not compile settle a mutant
        for verdict in ("input-gap", "assertion-gap", "source-survivor", "probed-survivor", "untested-change",
                        "weakened-test", "unreached", "timeout", "unstable", "build-error", "error",
                        "audit-disagreement", "unevaluated"):
            with self.subTest(verdict=verdict):
                report = {"findings": [{"id": sorted(self.killed)[0], "verdict": verdict}]}
                got = self.analyze("few", "--format", "json", "--candidates-from", self.write(json.dumps(report)))
                self.assertEqual(set(self.judged(got)), {sorted(self.killed)[0]})

    def test_other_fields(self):
        # What surrounds the findings is read past, also when it looks like one
        other = {"id": STALE, "verdict": "input-gap", "n": [-1.5e+3, 0, -0.0, 0.1, 10, 2E-1, True, False, None, [], {}, [[1], {"a": "}"}]],
                 "s": "\"\\/\b\f\n\r\t\u0001]"}
        one = sorted(self.killed)[0]
        report = {"x": other, "findings": [{"x": other, "id": one, "verdict": "input-gap"}], "y": [other]}
        numbers = '"x":[1e5,1E5,-1.5e+3,20e-1,0e1]'
        self.assertIn('"y":', json.dumps(report))
        for text in (json.dumps(report, indent=1), json.dumps(report).replace('"y":', numbers + ', "y":'), json.dumps({"type": "summary", "x": other}) + "\n"
                     + json.dumps(report["findings"][0]) + "\n"):
            got = self.analyze("few", "--format", "json", "--candidates-from", self.write(text))
            self.assertEqual(set(self.judged(got)), {one})
            self.assertNotIn("matched no mutant", got.stderr)

    def test_lines_and_jq(self):
        # A finding that also says it is a summary is one; jq prints findings over several lines
        two = [{"id": i, "verdict": "input-gap"} for i in sorted(self.open)[:2]]
        for text in ("\n".join(json.dumps(m, indent=2) for m in two), "\r\n  ".join(json.dumps(m) for m in two),
                     "\n".join(json.dumps(dict(m, type="summary")) for m in two)):
            got = self.analyze("few", "--format", "json", "--candidates-from", self.write(text))
            self.assertEqual(set(self.judged(got)), {m["id"] for m in two})

    def test_nothing_left(self):
        # Every mutant settled: none is judged, rather than all
        report = {"findings": [{"id": m["id"], "verdict": v} for m, v in
                               zip(self.first, ["killed", "ignored", "non-viable"])]}
        got = self.analyze("few", "--format", "json", "--candidates-from", self.write(json.dumps(report)))
        self.assertEqual(self.judged(got), {})
        self.assertIn("selected 0 of 3 mutants", got.stderr)
        one = sorted(self.open)[0]
        got = self.analyze("few", "--format", "json", "--candidates-from", self.write(json.dumps(report)), "--candidate", one)
        self.assertEqual(set(self.judged(got)), {one})

    def test_selected_by_rule_or_shard_is_matched(self):
        ids = self.write("".join(i + "\n" for i in self.open))
        for option in (["--exclude-rule", "comparison-boundary"], ["--shard", "1/2"]):
            got = self.analyze("few", "--format", "json", "--candidates-from", ids, *option)
            self.assertNotIn("matched no mutant", got.stderr)

    def test_refused(self):
        self.refused("--candidate", "", says=["--candidate", "1 to 16 characters", "got 0"])
        self.refused("--candidate", "a" * 17, says=["--candidate", "1 to 16 characters", "got 17"])
        one = next(iter(self.open))
        bad = {
            "empty": ("", ["names no mutant"]),
            "comments": ("# nothing\n\n", ["names no mutant"]),
            "long": (f"{one}\n{one}0\n", [":2:", "1 to 16"]),
            "word": (f"{one}\n\nnot-an-id\n", [":3:", "1 to 16"]),
            "upper": ("ABCDEF\n", [":1:"]),
            "nul": (f"{one}\0\n".encode(), ["NUL"]),
            "cut": (self.reports["json"][:-40], ["not a complete tmtc JSON or JSONL report"]),
            "cut line": (self.reports["jsonl"][:-5], ["not a complete tmtc JSON or JSONL report"]),
            "no findings": ('{"findings": []}', ["holds no findings"]),
            "summary only": ('{"type": "summary"}', ["holds no findings"]),
            "other": ('{"a": 1}', ["has a finding without"]),
            "elsewhere": (json.dumps({"findings": [], "x": {"id": one, "verdict": "input-gap"}}), ["holds no findings"]),
            "deep": ('{"a":' + "[" * 100000, ["not a complete tmtc JSON or JSONL report"]),
        }
        good = '{"id":"%s","verdict":"killed"}' % one
        for finding in ('{"id":"x y","verdict":"input-gap"}', '{"id":"%s","verdict":"input-gap"}' % one[:15],
                        '{"id":"%s","verdict":null}' % one, '{"id":"%s"}' % one, '{"verdict":"killed"}', '"text"', "[]",
                        '{"id":"%s","verdict":"survived"}' % one, '{"id":"%s","verdict":"killed","verdict":null}' % one,
                        '{"id":"%s","id":"%s","verdict":"killed"}' % (one, one), '{"id":"%s","verdict":"\\u006billed"}' % one):
            bad[f"finding {finding}"] = ('{"findings":[%s,%s]}' % (good, finding), ["gives an id" if finding.count('"id"') + finding.count('"verdict"') > 2 else "has a finding without"])
            if finding[0] == "{":
                bad[f"line {finding}"] = (f"{good}\n{finding}\n", bad[f"finding {finding}"][1])
        for value in ("garbage", '"\\q"', '"\\u00g0"', '"a\nb"', "-", "1.", "1e", "01", "00", "-01", ".5", "truefalse", "[1 2]", "[1,]", "{1:2}",
                      '{"a" 1}', '{"a":1 "b":2}', ""):
            bad[f"value {value}"] = ('{"findings":[%s],"x":%s}' % (good, value), ["not a complete tmtc"])
        whole = '{"findings":[%s]}' % good
        bad["findings null"] = ('{"findings":null,"id":"%s","verdict":"input-gap"}' % one, ["not a complete tmtc"])
        bad["findings twice"] = ('{"findings":[%s],"findings":[]}' % good, ["findings twice"])
        summary, left = '{"type":"summary"}', '"id":"%s","verdict":"input-gap"' % one
        bad["late summary"] = (f"{good}\n{summary}\n", ["not a complete tmtc"])
        bad["two summaries"] = (f"{summary}\n{summary}\n{good}\n", ["not a complete tmtc"])
        bad["escaped key"] = ('{"findings":[{"id":"%s","verdict":"killed","verdic\\u0074":"input-gap"}]}' % one,
                              ["not a complete tmtc"])
        bad["escaped findings"] = ('{"findings":[%s],"finding\\u0073":[{%s}]}' % (good, left), ["not a complete tmtc"])
        bad["type twice"] = ('{"type":"summary","type":null}\n{%s}' % left, ["not a complete tmtc"])
        for text in ('{%s,"findings":[%s]}' % (left, good), '{"findings":[%s],%s}' % (good, left),
                     '{"id":"%s","findings":[%s]}' % (one, good), '{"findings":[%s],"verdict":"input-gap"}' % good):
            bad[f"mixed {text}"] = (text, ["mixes a report and a finding"])
        for name, text in (("one line", good + good), ("after", f"{whole}\n{good}"), ("before", f"{good}\n{whole}"),
                           ("two", f"{whole}\n{whole}"), ("rest", f"{whole}\nx")):
            bad[f"joined {name}"] = (text, ["not a complete tmtc"])
        for name, (text, says) in bad.items():
            with self.subTest(name=name):
                self.refused("--candidates-from", self.write(text), says=says)
        # Cut at every byte, the end of the text standing at the end of a 256-byte buffer too
        for end in range(1, len(whole)):
            for text in (whole[:end], whole[:end].rjust(255)):
                self.refused("--candidates-from", self.write(text), says=["not a complete tmtc JSON or JSONL report"])
        self.refused("--candidates-from", str(self.root / "missing"), says=["cannot read", "missing"])
        self.refused("--candidates-from", str(self.root), says=["cannot read", "Is a directory"])
        self.refused("--candidates-from", self.write(one), "--candidates-from", self.write(one), says=["once"])
        result = run(self.root, "analyze", "--candidates-from")
        self.assertEqual(result.returncode, 1)
        self.assertIn("--candidates-from requires a path", result.stderr)

    def test_signal_warning(self):
        names = ("kill", "killpg", "tgkill", "sigqueue", "pidfd_send_signal")
        declared = "".join(f"int {name}(int, int);\n" for name in names)
        test = declared + "int f(int a) { if (a < 3) %s; return 0; }\n"
        cases = {test % f"{call}(a, 0)": call for call in names}
        for text in ("return kill (a, 0)", "(void)kill(a, 0)", "(kill)(a, 0)", "kill /* x */ (a, 0)", "kill // x\n(a, 0)",
                     "return a > kill(a, 0)", "{} else kill(a, 0)", "do kill(a, 0); while (0)", "f('\"'); kill(a, 0)",
                     "(void)(a / 2); kill(a, 0)", "(void)(a * 2); kill(a, 0)", "return a - kill(a, 0)", "return a-kill(a, 0)"):
            cases[test % text] = "kill"
        for text in ("p->kill(a)", "q.kill(a)", "f(a) // kill(a, 9)\n", "f(a) /* kill(a, 9) */", "(void)\"\\\"kill(1)\"",
                     "(void)\"a; kill(1, 2)\"", "overkill(a)", "kill_all(a)", "(void)kill"):
            cases["struct s { int (*kill)(int); } *p, q; int overkill(int), kill_all(int);\n"
                  + test % text] = None
        cases[declared + "#if 0\ndon't\n#endif\nint f(int a) { if (a < 3) kill(a, 0); return 0; }\n"] = "kill"
        for source, name in cases.items():
            with self.subTest(source=source):
                (self.proj / "sig.c").write_text(source)
                got = run(self.root, "list", "--dir", "proj", "--no-config", "--quiet", "--format", "json", "sig.c")
                self.assertEqual(got.returncode, 0, got)
                self.assertTrue(json.loads(got.stdout)["findings"], got)
                if name:
                    self.assertIn(f"sig.c calls {name}()", got.stderr)
                    self.assertEqual(got.stderr.count("PID namespace"), 1)
                else:
                    self.assertNotIn("PID namespace", got.stderr)
        # analyze runs them when told to (signal 0 to itself), and names only a file that has a selected mutant
        (self.proj / "sig.c").write_text(
            "#define _POSIX_C_SOURCE 200809L\n#include <signal.h>\n#include <unistd.h>\nint f(int a) { return a < 3 ? kill(getpid(), 0) : 1; }\n")
        (self.proj / "sig_test.c").write_text("int f(int); int main(void) { return 0; }\n")
        got = self.analyze("sig", "--format", "json", "--quiet", "--allow-signal-code")
        self.assertTrue(self.judged(got))
        self.assertIn("sig.c calls kill()", got.stderr)
        got = self.analyze("sig", "--format", "json", "--quiet")
        self.assertEqual(got.returncode, 1, got)
        self.assertEqual({m["verdict"] for m in json.loads(got.stdout)["findings"]}, {"ignored"})
        # what this report ignored is judged by the run in a VM that takes it over, and by no other
        report = self.write(got.stdout, "held.json")
        held = {m["id"] for m in json.loads(got.stdout)["findings"]}
        got = self.analyze("sig", "--format", "json", "--quiet", "--allow-signal-code", "--candidates-from", report)
        self.assertEqual(set(self.judged(got)), held)
        self.assertNotIn("ignored", self.judged(got).values())
        got = self.analyze("sig", "--format", "json", "--quiet", "--candidates-from", report)
        self.assertIn(f"{len(held)} ", got.stderr)
        self.assertIn("--allow-signal-code", got.stderr)
        got = self.analyze("sig", "--format", "json", "--candidate", STALE)
        self.assertNotIn("PID namespace", got.stderr)


if __name__ == "__main__":
    os.environ.pop("TMT_LOG", None)
    unittest.main()
