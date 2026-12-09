#!/usr/bin/env python3
"""S26: report format choice, baseline interrupts, multi-line source mutants, parse arguments,
instrumented outputs left in the project, the logic profile and limit guards.

Usage: cli_remaining.py <tmtc> <scratch dir> <verification/pict dir>
"""
import csv
import json
import os
import pty
import subprocess
import sys

tmtc, scratch, pict_dir = sys.argv[1], os.path.realpath(sys.argv[2]), sys.argv[3]
os.makedirs(scratch, exist_ok=True)


def run(args, cwd=None, env=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=600, cwd=cwd, env=env)


def rows(name):
    with open(os.path.join(pict_dir, name)) as f:
        return list(csv.DictReader(f, delimiter="\t"))


def project(name, files):
    root = os.path.join(scratch, name)
    os.makedirs(root)
    for rel, body in files.items():
        os.makedirs(os.path.dirname(os.path.join(root, rel)) or root, exist_ok=True)
        with open(os.path.join(root, rel), "w") as f:
            f.write(body)
    return root


# --- D1: the report format on stdout ------------------------------------------------------------
fmt_proj = project("fmt", {"x.c": "int f(int a) {\n  return a < 3;\n}\n"})


def stdout_of(args, tty):
    if not tty:
        return run(args).stdout
    master, slave = pty.openpty()
    pr = subprocess.Popen(args, stdout=slave, stderr=subprocess.DEVNULL)
    os.close(slave)
    chunks = []
    while True:
        try:
            data = os.read(master, 65536)
        except OSError:
            break
        if not data:
            break
        chunks.append(data)
    pr.wait(timeout=60)
    os.close(master)
    return b"".join(chunks).decode(errors="replace")


def kind_of(text):
    if text.startswith("{"):
        return "json"
    if text.startswith("## targeted-mutation-c Report"):
        return "markdown"
    return "text"


for r in rows("format_select.tsv"):
    args = [tmtc, "list", "--dir", fmt_proj, "--no-config"]
    if r["Format"] != "none":
        args += ["--format", r["Format"]]
    if r["Summary"] == "yes":
        args.append("--markdown-summary")
    args.append("x.c")
    want = r["Format"] if r["Format"] != "none" else ("markdown" if r["Summary"] == "yes"
                                                      else ("text" if r["Stdout"] == "tty" else "json"))
    got = kind_of(stdout_of(args, r["Stdout"] == "tty"))
    assert got == want, f"format {r}: got {got}"
print("[cli] S26 --markdown-summary gives Markdown on a pipe; --format always wins.")
