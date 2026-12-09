#!/usr/bin/env python3
"""Every option `tmtc --help` names is documented in README.md (in a code span or block).

Usage: readme_options.py <tmtc> <README.md>
"""
import re
import subprocess
import sys

tmtc, readme = sys.argv[1], sys.argv[2]
help_text = subprocess.run([tmtc, "--help"], capture_output=True, text=True, check=True).stdout
# Every option the help names, wherever it stands (usage lines, a second option on a line, the text)
options = sorted(set(re.findall(r"(?<![\w-])(--[a-z][a-z0-9-]*)", help_text)))
assert len(options) > 20, f"--help lists too few options: {options}"
doc = open(readme, encoding="utf-8").read()
# In a code span or code block of the README (`explain <ID> --from <REPORT>` documents --from)
code = "\n".join(re.findall(r"```.*?```|`[^`\n]+`", doc, re.S))
missing = [o for o in options if not re.search(r"(?<![\w-])" + re.escape(o) + r"(?![a-z0-9-])", code)]
assert not missing, f"options in --help but not in README.md: {', '.join(missing)}"
print(f"[cli] README documents all {len(options)} options of --help.")
