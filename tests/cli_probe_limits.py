"""Probe command budgets and periodic progress."""
import csv
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / 'a.c').write_text('int f(int x){return x < 3;}\n'
                              'int main(int argc,char **argv){if(argc>1)return 0; f(3); return 0;}\n')
    for name in ('a.suite', 'b.suite'):
        (root / name).touch()
    with open('verification/pict/probe_limits.tsv') as rows:
        for scope, limit, output in list(csv.reader(rows, delimiter='\t'))[1:]:
            args = [cli, 'analyze', '--no-config', '--build-cmd', '$CC a.c -o app',
                    '--lines', 'a.c:1', '--rule', 'comparison-boundary', '--test-cmd', 'sleep .15; ./app']
            if scope != 'full':
                second = './app skip' if scope == 'one' else './app'
                args += ['--test-files', '*.suite', '--test-file-cmd',
                         'case {file} in *a.suite) sleep .15; ./app;; *) sleep .35; '+second+';; esac']
            if limit != 'auto':
                args += ['--timeout', '12' if limit == 'fixed' else '2']
            if output != 'default':
                args += ['--progress'] if output == 'verbose' else ['--progress', '--quiet']
            p = subprocess.run(args, cwd=root, text=True, capture_output=True,
                               env=dict(os.environ, TMT_PROGRESS_INTERVAL_SEC='0.05'))
            assert p.returncode == 2, p.stderr
            lines = [line for line in p.stderr.splitlines() if '[tmtc] progress:' in line]
            if output != 'verbose':
                assert 'selected test limit' not in p.stderr, p.stderr
            if output == 'quiet':
                assert not lines, p.stderr
                continue
            active = re.findall(r'active=([0-9a-f]{16}) (\d+\.\d+)s/(\d+\.\d+)s', p.stderr)
            assert active and '100.0%' in lines[-1] and 'active=' not in lines[-1], p.stderr
            assert any(float(age) > 0 for _, age, _ in active), p.stderr
            limits = {float(value) for _, _, value in active}
            if limit != 'auto':
                assert limits == {12 if limit == 'fixed' else 5}, p.stderr
            if output == 'verbose' and scope != 'full':
                pairs = re.findall(r'selected test limit ([\d.]+)s .*baseline ([\d.]+)s', p.stderr)
                assert len(pairs) == (2 if scope == 'both' else 1), p.stderr
                for i in range(len(pairs)):
                    assert f'(file {i+1}/{len(pairs)}, baseline ' in p.stderr, p.stderr
                assert limits == {float(value) for value, _ in pairs}, p.stderr
                if limit == 'auto':
                    assert all(abs(float(v)-5-5*float(b)) < .004 for v, b in pairs), p.stderr
                    if scope == 'both':
                        assert len(limits) == 2, p.stderr

    # Both workers fail without divergence, then run controls and confirmations.
    (root / 'a.c').write_text('int f(int n){return n && n;}\nint g(int n){return n && n;}\n'
                              'int main(void){return !f(3) || !g(3);}\n')
    command = ('case "$TMT_C_TRACE_DIR" in */trial-0-*) sleep .85;; '
               '*/recheck-*) sleep .95;; *) sleep .2;; esac; ./app || exit 1; '
               'case "$TMT_C_TRACE_DIR" in */recheck-*) echo confirmed >> checks;; esac; '
               'if test -n "$TMT_C_MUTANT"; then exit 18; fi')
    p = subprocess.run([cli, 'analyze', '--no-config', '--build-cmd', '$CC a.c -o app',
                        '--test-cmd', './app', '--lines', 'a.c:1-2', '--full', '--rule', 'logical-op',
                        '--test-files', '*.suite', '--test-file-cmd', command+' # {file}',
                        '-j', '2', '--progress'], cwd=root, text=True, capture_output=True,
                       env=dict(os.environ, TMT_PROGRESS_INTERVAL_SEC='0.05'))
    assert p.returncode == 0, p.stderr
    assert (root / 'checks').read_text().splitlines() == ['confirmed'] * 2, p.stderr
    selected = set(re.findall(r'([0-9a-f]{16}) selected test limit ([\d.]+)s', p.stderr))
    shown = set(re.findall(r'active=([0-9a-f]{16}) [\d.]+s/([\d.]+)s', p.stderr))
    assert len(selected) == 2 and shown == selected, p.stderr
    # While worker 1 switches commands, worker 0's original trial remains oldest.
    ages = re.findall(r'progress: 0/2 .*active=[0-9a-f]{16} ([\d.]+)s/', p.stderr)
    assert any(float(age) >= .65 for age in ages), p.stderr
