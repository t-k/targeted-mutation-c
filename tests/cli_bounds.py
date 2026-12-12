"""Conservative snprintf witness estimates in instrumented campaigns."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

# Pairwise cases for format, argument type and result reuse.
cases = [
    ("simple", "array", "original"),
    ("simple", "pointer", "original"),
    ("simple", "array", "reassigned"),
    ("width", "array", "original"),
    ("width", "pointer", "reassigned"),
]

source = """#include <stdio.h>
struct names { char a[64], b[64], c[128]; };
"""
expected = {}
for i, (fmt, arg, value) in enumerate(cases):
    source += f"""static int f{i}(const struct names *p) {{
  char prefix[512];
  const char *ptr = p->a;
  (void)ptr;
  int length = snprintf(prefix, sizeof(prefix), "projects/{'%s' if fmt == 'simple' else '%10s'}/locations/%s/queues/%s/tasks/",
                        {'p->a' if arg == 'array' else 'ptr'}, p->b, p->c);
  {'length = 123;' if value == 'reassigned' else ''}
"""
    for offset in (1, 2):
        expected[source.count("\n") + offset] = i == 0
    source += """  if (length > 0 &&
      (size_t)length < sizeof(prefix)) return 1;
  return 0;
}
"""
source += 'int main(void) { struct names n = {"a", "b", "c"}; return !('
source += ' && '.join(f'f{i}(&n)' for i in range(len(cases))) + '); }\n'

with tempfile.TemporaryDirectory() as tmp:
    Path(tmp, 'a.c').write_text(source)
    lines = [s for line in expected for s in ('--lines', f'a.c:{line}')]
    p = subprocess.run([Path(sys.argv[1]).resolve(), 'analyze', '--no-config',
                        '--build-cmd', '"$CC" -std=c11 a.c -o app', '--test-cmd', './app',
                        '--rule', 'comparison-boundary', '--format', 'json', *lines],
                       cwd=tmp, capture_output=True, text=True)
    assert p.returncode == 2, (p.returncode, p.stderr, p.stdout[:512])
    findings = json.loads(p.stdout)['findings']
    assert sorted(m['line'] for m in findings) == sorted(expected), findings
    for m in findings:
        assert m['verdict'] == 'input-gap' and m['witness'], m
        if expected[m['line']]:
            assert 'outside snprintf success range [35, 288]' in m['witness'], m
        else:
            assert 'snprintf' not in m['witness'], m
