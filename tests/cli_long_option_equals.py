#!/usr/bin/env python3
"""`--name=value` is accepted for every option that takes a value, and means `--name value`.

The list of options that take a value (value_flags in config.c) must match the parser: an option
whose branch reads the next argument is in the list, and no other. For each listed option, the
`=` form and the two-word form give the same exit status and the same output on a small project,
and a few options are checked for their effect. Options that take no value reject `=`.

The PICT table (verification/pict/long_option_equals.tsv) crosses the option kind (Value
--parse-arg, Boolean --full, Unknown --nope, Short -j), the shape of the text after `=` and whether
the word follows a value option written as two words (then it is that option's value, whatever it
looks like).

Usage: cli_long_option_equals.py <tmtc> <scratch dir> <config.c> [<pict tsv>]
"""
import os
import re
import subprocess
import sys

tmtc, scratch, config_c = os.path.abspath(sys.argv[1]) if os.sep in sys.argv[1] else sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]
os.makedirs(scratch, exist_ok=True)
src = open(config_c, encoding="utf-8").read()

# The options value_flags lists, and the options whose parser branch reads argv[++i]/argv[i + 1]
listed = set(re.findall(r'"(--[a-z][a-z0-9-]*)"', src[src.index("static const char *value_flags[]"):src.index("NULL", src.index("static const char *value_flags[]"))]))
body = src[src.index("static int parse_split_args(int argc, char **argv, tmt_config *cfg, char *err, size_t err_cap) {\n"):]
reads = set()
for branch in re.split(r"(?=\} else if \(|^\s+if \(strcmp\(a, )", body, flags=re.M):
    head = branch.split("{", 1)[0]
    names = re.findall(r'strcmp\(a, "(--[a-z][a-z0-9-]*)"\) == 0', head)
    if names and ("argv[++i]" in branch or "argv[i + 1]" in branch):
        reads.update(names)
assert listed == reads, f"value_flags differs from the parser: missing {sorted(reads - listed)}, extra {sorted(listed - reads)}"

A_C = "int f(int x) {\n  return x >= 5;\n}\nint g(int x) {\n  return x < 3;\n}\n"
env = dict(os.environ, TMT_PROGRESS_INTERVAL_SEC="3600")
counter = [0]


def run(*args):
    """Run tmtc in a fresh project; return status, output and the files it wrote (paths as `.`)."""
    counter[0] += 1
    d = os.path.join(scratch, str(counter[0]))
    os.makedirs(d)
    with open(os.path.join(d, "a.c"), "w") as f:
        f.write(A_C)
    r = subprocess.run([tmtc, *args], cwd=d, capture_output=True, text=True, env=env)
    noise = ("load average", "appeared in", "during the run")
    err = "\n".join(l for l in r.stderr.splitlines() if not any(n in l for n in noise))
    files = {}
    for root, _, names in os.walk(d):
        for n in names:
            path = os.path.join(root, n)
            with open(path, "rb") as f:
                files[os.path.relpath(path, d)] = f.read().replace(d.encode(), b".")
    return r.returncode, r.stdout.replace(d, "."), err.replace(d, "."), files


# A value each option accepts: both forms succeed and give the same status, output and files.
# Every listed option has one, so a newly listed option needs a sample here.
valid = {"--proof-cmd": "true", "--proof-failure-exit": "10", "--test-killed-exit": "1,19", "--test-error-exit": "2", "--sanitizer-baseline-timeout": "10", "--sanitizer-jobs": "1", "--sanitizer-scope": "all", "--format": "json", "--lines": "a.c:2-2", "--parse-arg": "-DX=1", "--mutators": "full",
         "--rule": "comparison-boundary", "--exclude-rule": "comparison-boundary", "--jobs": "1",
         "--shard": "1/2", "--min-score": "0", "--timeout": "5", "--network": "inherit",
         "--dir": ".", "--work-dir": "wd", "--build-cmd": "true", "--build-cmd-file": "a.c", "--test-cmd": "true",
         "--test-file-cmd": "true {}", "--test-files": "t/*.sh", "--include": "a.c", "--exclude": "b.c",
         "--clone-exclude": "build", "--clone-include": "../tools", "--candidate": "0", "--candidates-from": "a.c", "--audit": "1", "--sanitizer-build-cmd": "true",
         "--sanitizer-test-cmd": "true", "--sanitizer-baseline-log": "san-base.log", "--baseline-timeout": "10", "--build-timeout": "10",
         "--kill-grace": "1", "--timeout-recheck": "serial", "--after-abnormal-exit": "x", "--after-failed-trial": "x",
         "--checkpoint": "cp.jsonl", "--write-baseline": "base.json", "--skip-killed-from": "x",
         "--sample-prior-killed": "1", "--out": "o.txt", "--json-out": "o.json", "--jsonl-out": "o.jsonl",
         "--sarif-out": "o.sarif", "--markdown-out": "o.md", "--html-out": "o.html", "--emit-todos": "todo.md"}
empty_toml = os.path.join(scratch, "empty.toml")
open(empty_toml, "w").close()
valid["--config"] = empty_toml
needs_setup = {"--since", "--baseline", "--from"}  # a git history or a report; compared below
missing = sorted(listed - set(valid) - needs_setup)
assert not missing, f"no valid sample for {missing}"
for flag in sorted(listed - needs_setup):
    two = run("list", "--no-config", flag, valid[flag], "a.c")
    one = run("list", "--no-config", f"{flag}={valid[flag]}", "a.c")
    assert one == two, (flag, one[:3], two[:3], sorted(one[3]), sorted(two[3]))
    assert two[0] == 0, (flag, two[2])
# Every listed option: a value that starts with `-` and holds `=` is judged the same in both forms
for flag in sorted(listed):
    two = run("list", "--no-config", flag, "-x=y", "a.c")
    one = run("list", "--no-config", f"{flag}=-x=y", "a.c")
    assert one == two, (flag, one[:3], two[:3], sorted(one[3]), sorted(two[3]))

# Effects: the value reaches the option
rc, out, err, _ = run("list", "--no-config", "--format=text", "a.c")  # JSON is the default off a TTY
assert rc == 0 and not out.lstrip().startswith("{") and "mutants" in out, (rc, out, err)
_, all_sites, _, _ = run("list", "--no-config", "--format=json", "a.c")
_, one_line, _, _ = run("list", "--no-config", "--format=json", "--lines=a.c:2-2", "a.c")
assert one_line != all_sites and '"line":5' not in one_line.replace(" ", ""), one_line
# The word after a two-word value option is its value, even when it looks like --x=y
import json
rc, out, err, _ = run("list", "--no-config", "--parse-arg", "--format=text", "a.c")
assert rc == 0 and json.loads(out)["scan"]["parser_args"].endswith(" --format=text"), (out, err)
rc, out, err, _ = run("list", "--no-config", "--parse-arg=-DX=1", "a.c")
assert rc == 0 and json.loads(out)["scan"]["parser_args"].endswith(" -DX=1"), (out, err)
# explain: subcommand first, --from=FILE, then the target
_, report, _, _ = run("list", "--no-config", "--format=json", "a.c")
rep = os.path.join(scratch, "report.json")
with open(rep, "w") as f:
    f.write(report)
# --config=FILE reads that file (without --no-config): its parse_arg reaches the parser
toml = os.path.join(scratch, "parse.toml")
with open(toml, "w") as f:
    f.write('parse_arg = "-DFROM_TOML=1"\n')
got = run("list", f"--config={toml}", "--format=json", "a.c")
assert got == run("list", "--config", toml, "--format=json", "a.c"), got[:3]
assert got[0] == 0 and "-DFROM_TOML=1" in json.loads(got[1])["scan"]["parser_args"], got[:3]
first_id = json.loads(report)["findings"][0]["id"]
got = run("explain", f"--from={rep}", first_id)
assert got == run("explain", "--from", rep, first_id), got[:3]
assert got[0] == 0 and json.loads(got[1])["id"] == first_id, got[:3]

# --help, --version and --list-rules still end parsing before a later `--full=1`, and the first
# bad argument is the one reported
for early in ("--help", "--version", "--list-rules"):
    rc, out, err, _ = run(early, "--full=1")
    assert rc == 0 and out, (early, err)
rc, _, err, _ = run("list", "--no-config", "--formatt", "--full=1", "a.c")
assert rc != 0 and "unknown option '--formatt'" in err, err
rc, _, err, _ = run("--", "--full=1")
assert rc != 0 and "unknown option '--'" in err, err

# Errors
rc, _, err, _ = run("list", "--no-config", "--full=1", "a.c")
assert rc != 0 and "option '--full' does not take a value" in err, err
rc, _, err, _ = run("list", "--no-config", "--formatt=json", "a.c")
assert rc != 0 and "unknown option '--formatt=json'" in err and "Did you mean '--format'?" in err, err
rc, _, err, _ = run("list", "--no-config", "--nope=1", "a.c")
assert rc != 0 and "unknown option '--nope=1'" in err, err
rc, _, err, _ = run("list", "--no-config", "-j=2", "a.c")
assert rc != 0 and "unknown option '-j=2'" in err, err
if len(sys.argv) > 4:
    import csv
    shapes = {"Plain": "X", "LeadingDash": "-DX", "ContainsEquals": "-DX=1", "Empty": ""}
    names = {"Value": "--parse-arg", "Boolean": "--full", "Unknown": "--nope", "Short": "-j"}
    with open(sys.argv[4], newline="") as f:
        for row in csv.DictReader(f, delimiter="\t"):
            word = f"{names[row['Kind']]}={shapes[row['Shape']]}"
            label = tuple(row.values())
            if row["Position"] == "AfterTwoWordValueOption":
                got = run("list", "--no-config", "--parse-arg", word, "a.c")
                assert got == run("list", "--no-config", f"--parse-arg={word}", "a.c"), label
                assert got[0] == 0, (label, got[2])
                assert json.loads(got[1])["scan"]["parser_args"].endswith(" " + word), (label, got[1])
            elif row["Kind"] == "Value":
                got = run("list", "--no-config", word, "a.c")
                assert got == run("list", "--no-config", "--parse-arg", shapes[row["Shape"]], "a.c"), label
                if shapes[row["Shape"]]:
                    assert json.loads(got[1])["scan"]["parser_args"].endswith(" " + shapes[row["Shape"]]), (label, got[1])
            else:
                rc, _, err, _ = run("list", "--no-config", word, "a.c")
                want = ("option '--full' does not take a value" if row["Kind"] == "Boolean"
                        else f"unknown option '{word}'")
                assert rc != 0 and want in err, (label, err)
print("cli_long_option_equals: ok")
