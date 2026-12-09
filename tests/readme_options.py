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
# Every option the parser takes is in --help, or among those that change nothing (named in README)
if len(sys.argv) > 3:
    parsed = sorted(set(re.findall(r'strcmp\(a, "(--[a-z][a-z0-9-]*)"\)', open(sys.argv[3], encoding="utf-8").read())))
    noop = {"--no-weakened-tests", "--audit-ignores", "--timeout-recheck", "--after-abnormal-exit", "--after-failed-trial",
            "--skip-killed-from", "--sample-prior-killed", "--ignore-likely-equivalent"}
    hidden = [o for o in parsed if o not in options]
    assert not hidden, f"options the parser takes but --help does not name: {', '.join(hidden)}"
    undocumented = [o for o in sorted(noop) if not re.search(r"(?<![\w-])" + re.escape(o) + r"(?![a-z0-9-])", code)]
    assert not undocumented, f"options with no effect missing from README.md: {', '.join(undocumented)}"
    # The one-letter aliases the parser takes are in --help too
    short = sorted(set(re.findall(r'strcmp\(a, "(-[a-zA-Z])"\)', open(sys.argv[3], encoding="utf-8").read())))
    missing_short = [o for o in short if not re.search(r"(?<![\w-])" + re.escape(o) + r"(?![\w-])", help_text)]
    assert not missing_short, f"one-letter options the parser takes but --help does not name: {', '.join(missing_short)}"
    short_undoc = [o for o in short if not re.search(r"(?<![\w-])" + re.escape(o) + r"(?![\w-])", code)]
    assert not short_undoc, f"one-letter options missing from README.md: {', '.join(short_undoc)}"
print(f"[cli] README documents all {len(options)} options of --help.")
