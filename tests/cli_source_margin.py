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
    def listed(options):
        result = subprocess.check_output([args[0], "list", *args[2:6], *options, "--format", "json", "lib.c"])
        return json.loads(result)["findings"]

    assert not any(f["rule"] == "comparison-margin" for f in listed([]))
    ids = {f["id"] for f in listed(["--rule", "comparison-margin"])}
    assert len(ids) == 2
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
                command.write_text("#" * (65534 - len(build)) + "\n" + build)
                opts = ["--build-cmd-file", str(command)]
            result = subprocess.run(args + opts + ["--test-cmd", test, "lib.c"], capture_output=True, text=True)
            assert result.returncode == (0 if check == "strong" else 2), result
            findings = json.loads(result.stdout)["findings"]
            assert {f["id"] for f in findings} == ids, result
            expected = "killed" if check == "strong" else "source-survivor"
            assert len(findings) == 2 and all(f["verdict"] == expected for f in findings), result
    # Only the second executable exercises the changed boundary.
    (root / "lib.c").write_text("int f(T i, T n) { return i < n; }\n")
    build = "$CC -DT=int lib.c main.c -o a && $CC -DT=unsigned lib.c main.c -o b"
    for check, code in [("f(1,~0u)!=1 || f(1,0)!=0", 2), ("f(1,2)!=1 || f(2,2)!=0", 0)]:
        (root / "main.c").write_text("int f(T,T); int main(void){return (T)-1 < 0 ? 0 : (" + check + ");}\n")
        result = subprocess.run(args + ["--build-cmd", build, "--test-cmd", "./a && ./b", "lib.c"],
                                capture_output=True, text=True)
        assert result.returncode == code, result
        assert len(json.loads(result.stdout)["findings"]) == 2, result
    (root / "lib.c").write_text("int f(T i, T n) { return i <\n n; }\n")
    result = subprocess.run(args + ["--build-cmd", build, "--test-cmd", "./a && ./b", "lib.c"],
                            capture_output=True, text=True)
    findings = json.loads(result.stdout)["findings"]
    assert len(findings) == 2 and all(f["verdict"] == "non-viable" for f in findings), result
    (root / "lib.c").write_text("int f(int n) { return (__COUNTER__ + 0) < n; }\n")
    (root / "main.c").write_text("int f(int); int main(void){return !f(2);}\n")
    result = subprocess.run(args + ["--build-cmd", "$CC lib.c main.c -o a", "--test-cmd", "./a", "lib.c"],
                            capture_output=True, text=True)
    assert json.loads(result.stdout)["summary"]["survived"] == 2, result
    for data in [b"", b"true\0false", b"x" * 65536, None]:
        if data is None:
            command.unlink()
        else:
            command.write_bytes(data)
        result = subprocess.run(args + ["--build-cmd-file", str(command), "--test-cmd", "true", "lib.c"],
                                capture_output=True, text=True)
        assert result.returncode == 1 and "--build-cmd-file" in result.stderr, result
