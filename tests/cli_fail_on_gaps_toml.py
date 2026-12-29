"""PICT matrix (fail_on_gaps_toml.tsv). Configuration, command defaults and explicit overrides of the gap gate."""
import json
import unittest

from cli_gate_flags import Case, GapGate, SMALL, table


class ConfigGate(Case):
    def test_table(self):
        self.each_row(table("fail_on_gaps_toml"), self.check)

    def check(self, i, row):
        source, cli, command, outcome = (row[k] for k in ("Toml", "Cli", "Command", "Outcome"))
        files = {"a.c": SMALL, "t.c": GapGate.FULL if outcome == "clean" else GapGate.WEAK}
        if source != "none":
            section, value = source.split("_")
            files["tmt.toml"] = {"top": "", "foreign": "[rust]\n", "c": "[c]\n"}[section] + f"fail_on_gaps = {value}\n"
        proj = self.project(str(i), files)
        args = ["baseline", "--out", "known.tsv"] if command == "baseline" else ["analyze"]
        if outcome == "low_score":
            args += ["--min-score", "100"]
        res = self.run_tmtc(proj, *args, *GapGate.FLAGS[cli], "--format", "json", "--build-cmd",
                            "$CC a.c t.c -o t", "--test-cmd", "./t", "a.c")
        gate = cli == "fail" or (cli == "none" and command == "analyze" and source not in ("top_false", "c_false"))
        self.assertEqual(res.returncode, 2 if outcome == "low_score" or (outcome == "gaps" and gate) else 0, res.stderr)
        self.assertEqual(bool(json.loads(res.stdout)["summary"]["survived"]), outcome != "clean")
        self.assertEqual((proj / "known.tsv").exists(), command == "baseline")

    def test_top_level_without_override(self):
        self.check(0, dict(Toml="top_false", Cli="none", Command="analyze", Outcome="gaps"))

    def test_invalid(self):
        for i, value in enumerate(('\v"false"', '\r"false"', "yes", "0", "1", '"false"', "", '""', "'true'")):
            proj = self.project(str(i), {"a.c": SMALL, "tmt.toml": f"[c]\nfail_on_gaps = {value}\n"})
            res = self.run_tmtc(proj, "list", "a.c")
            self.assertEqual(res.returncode, 1, value)
            self.assertIn("forbidden control" if value.startswith("\v") else "fail_on_gaps", res.stderr)


if __name__ == "__main__":
    unittest.main(module=__name__, defaultTest="ConfigGate")
