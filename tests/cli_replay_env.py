"""Match test child environments to the report across both replay paths."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1]).resolve()
table = Path(__file__).resolve().parents[1] / "verification/pict/replay_env.tsv"
keys = ["TMT_MUTANT_" + key for key in ("FN", "FILE", "LINE", "ID")]
with table.open() as rows, tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    for i, row in enumerate(csv.DictReader(rows, delimiter="\t")):
        work = root / str(i)
        work.mkdir()
        log = root / f"{i}.log"
        (work / "m.c").write_text("int left(int x){return x && x;}\nint right(int x){return x && x;}\n")
        (work / "main.c").write_text("int left(int), right(int); int main(void){left(3); right(9); return 0;}\n")
        env = {k: v for k, v in os.environ.items() if k not in keys}
        if row["Parent"] == "stale":
            env.update(dict.fromkeys(keys, "stale"))
        env["ENV_LOG"] = str(log)
        check = 'test -z "' + "".join("${" + k + "+x}" for k in keys) + '"'
        test = """printf '%s|%s|%s|%s\\n' "$TMT_MUTANT_FN" "$TMT_MUTANT_FILE" "$TMT_MUTANT_LINE" "$TMT_MUTANT_ID" >> "$ENV_LOG" && ./app"""
        args = ["--source-only"] if row["Mode"] == "source" else []
        result = subprocess.run([binary, "analyze", "--no-config", "--full", "--rule", "logical-op", *args, "-j", row["Jobs"],
                                 "--build-cmd", check + ' && "$CC" m.c main.c -o app',
                                 "--test-cmd", test, "--format", "json", "m.c"],
                                cwd=work, env=env, capture_output=True, text=True)
        assert result.returncode == 2, (row, result.stderr)
        findings = json.loads(result.stdout)["findings"]
        expected = {f"{m['fn']}|{m['file']}|{m['line']}|{m['id']}" for m in findings}
        lines = log.read_text().splitlines()
        lines = lines[:1] + [line for line in lines[1:] if line != '|||']
        assert lines[0] == "|||" and set(lines[1:]) <= expected, (row, lines, expected)
        assert {line.split("|")[0] for line in lines[1:]} == {"left", "right"}, (row, lines, findings)
        if args:
            assert set(lines[1:]) == expected, (row, lines, expected)
