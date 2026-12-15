"""Check guarded source replays and file-backed builds."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    command = root / "build command"
    args = [sys.argv[1], "analyze", "--no-config", "--dir", tmp, "--source-only",
            "--rule", "comparison-margin", "--format", "json", "--quiet"]
    (root / "lib.c").write_text("int f(unsigned i, unsigned n) { return i < n; }\n")
    with open("verification/pict/source_margin.tsv") as table:
        for copies, mode, check in list(csv.reader(table, delimiter="\t"))[1:]:
            body = "f(1,2)!=1 || f(2,2)!=0" if check == "strong" else "f(1,0)!=0 || f(1,~0u)!=1"
            (root / "main.c").write_text("int f(unsigned,unsigned); int main(void){return " + body + ";}\n")
            build = "$CC lib.c main.c -o a"
            test = "./a"
            if copies == "two":
                build += " && $CC lib.c main.c -o b"
                test += " && ./b"
            opts = ["--build-cmd", build]
            if mode == "file":
                command.write_text("#" * 14779 + "\n" + build)
                opts = ["--build-cmd-file", str(command)]
            result = subprocess.run(args + opts + ["--test-cmd", test, "lib.c"], capture_output=True, text=True)
            assert result.returncode == (0 if check == "strong" else 2), result
            findings = json.loads(result.stdout)["findings"]
            expected = "killed" if check == "strong" else "survived"
            assert len(findings) == 2 and all(f["verdict"] == expected for f in findings), result
    for data in [b"", b"true\0false", b"x" * 65536, None]:
        if data is None:
            command.unlink()
        else:
            command.write_bytes(data)
        result = subprocess.run(args + ["--build-cmd-file", str(command), "--test-cmd", "true", "lib.c"],
                                capture_output=True, text=True)
        assert result.returncode == 1 and "--build-cmd-file" in result.stderr, result
