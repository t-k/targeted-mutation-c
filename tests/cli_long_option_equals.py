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


# A value each option accepts or rejects the same way in both forms (the comparison is the point)
sample = {"--format": "json", "--lines": "a.c:2-2", "--parse-arg": "-DX=1", "--mutators": "full",
          "--rule": "comparison-boundary", "--exclude-rule": "comparison-boundary", "--jobs": "1",
          "--shard": "1/2", "--min-score": "0", "--timeout": "5", "--network": "inherit"}
for flag in sorted(listed):
    value = sample.get(flag, "-x=y")  # a value that starts with `-` and holds `=`
    two = run("list", "--no-config", flag, value, "a.c")
    one = run("list", "--no-config", f"{flag}={value}", "a.c")
    assert one == two, (flag, value, one[:3], two[:3], sorted(one[3]), sorted(two[3]))

# Effects: the value reaches the option
rc, out, err, _ = run("list", "--no-config", "--format=json", "a.c")
assert rc == 0 and out.lstrip().startswith("{"), (rc, out, err)
_, all_sites, _, _ = run("list", "--no-config", "--format=json", "a.c")
_, one_line, _, _ = run("list", "--no-config", "--format=json", "--lines=a.c:2-2", "a.c")
assert one_line != all_sites and '"line":5' not in one_line.replace(" ", ""), one_line
# The word after a two-word value option is its value, even when it looks like --x=y
rc, _, err, _ = run("list", "--no-config", "--parse-arg", "--format=text", "a.c")
assert rc == 0, err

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
            elif row["Kind"] == "Value":
                got = run("list", "--no-config", word, "a.c")
                assert got == run("list", "--no-config", "--parse-arg", shapes[row["Shape"]], "a.c"), label
            else:
                rc, _, err, _ = run("list", "--no-config", word, "a.c")
                want = ("option '--full' does not take a value" if row["Kind"] == "Boolean"
                        else f"unknown option '{word}'")
                assert rc != 0 and want in err, (label, err)
print("cli_long_option_equals: ok")
