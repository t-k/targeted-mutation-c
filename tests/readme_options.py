#!/usr/bin/env python3
"""Every option `tmtc --help` lists is documented in README.md (as `--option` in code).

Usage: readme_options.py <tmtc> <README.md>
"""
import re
import subprocess
import sys

tmtc, readme = sys.argv[1], sys.argv[2]
help_text = subprocess.run([tmtc, "--help"], capture_output=True, text=True, check=True).stdout
options = sorted(set(re.findall(r"^\s+(?:-\w, )?(--[a-z][a-z0-9-]*)", help_text, re.M)))
assert len(options) > 20, f"--help lists too few options: {options}"
doc = open(readme, encoding="utf-8").read()
missing = [o for o in options if not re.search(r"`" + re.escape(o) + r"(?![a-z0-9-])", doc)]
assert not missing, f"options in --help but not in README.md: {', '.join(missing)}"
print(f"[cli] README documents all {len(options)} options of --help.")
