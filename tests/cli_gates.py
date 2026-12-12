"""CLI scan gates, build diagnostics and replay limits."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()


def run(*args, rc=0):
    p = subprocess.run([cli, *args], cwd=root, capture_output=True, text=True)
    assert p.returncode == rc, (args, p.returncode, p.stderr, p.stdout[:500])
    return p


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    source = root / 'a.c'
    source.write_text('#ifdef BAD\n#error partial\n#endif\nint f(int x){return x < 3;}\n'
                      'int main(void){return f(2)!=1 || f(3)!=0;}\n')
    help_text = run('analyze', '--help').stdout
    for flag in ('--rule pr-revert', '--no-test-files', '--sanitizer-jobs', '--fail-on-parse-error'):
        assert flag in help_text, flag
    for flag, other in (('--lines', '--since'), ('--since', '--lines')):
        assert any(line.strip().startswith(flag+' ') and other in line for line in help_text.splitlines())
    for bad in ('0', '-2', '65', '2x', ''):
        run('list', '--sanitizer-jobs='+bad, 'a.c', rc=1)
    build = '$CC a.c -o app'
    base = ['--build-cmd', build, '--test-cmd', './app', '--lines', 'a.c:4', '--rule', 'comparison-boundary']
    with open('verification/pict/strict_scan.tsv') as rows:
        for mode, parse, strict in list(csv.reader(rows, delimiter='\t'))[1:]:
            args = base + ['--format', 'json', '--sanitizer-jobs=1', '--sanitizer-baseline-timeout=10']
            if parse == 'partial':
                args += ['--parse-arg=-DBAD']
            if strict == 'on':
                args += ['--fail-on-parse-error']
            p = run(mode, *args, rc=int(strict == 'on' and parse == 'partial'))
            record, = json.loads(p.stdout)['findings']
            assert record['probe_eligible'] and record['mut_op_or_mode'] and record['param_u64'] == 0
            assert (record['site_id'] is None) == (mode == 'list')
    (root / 'tmt.toml').write_text('test_files = "*.suite"\ntest_file_cmd = "exit 42 # {}"\n')
    (root / 'a.suite').touch()
    run('analyze', *base, '--no-test-files')
    run('analyze', *base, rc=1)
    p = run('analyze', '--no-config', '--build-cmd', build, '--test-cmd', 'touch ran',
            '--lines', 'a.c:1', '--fail-on-empty', '--format=json', '--out=result.json', rc=1)
    assert '--fail-on-empty' in p.stderr and not (root / 'ran').exists(), p.stderr
    assert json.loads((root / 'result.json').read_text())['summary']['mutants_total'] == 0
    p = run('analyze', '--no-config', '--build-cmd', 'true', '--test-cmd', 'true', 'a.c', rc=1)
    assert 'make -W' in p.stderr, p.stderr
    p = run('analyze', '--no-config', *base, '--build-cmd', build+' && touch "$TMT_WORK_DIR/link-args-limit"', '--format=json')
    assert json.loads(p.stdout)['link_args_limit']
    p = run('analyze', '--no-config', *base, '--progress', '--test-files', '*.suite', '--test-file-cmd', './app {}')
    assert 'selected test limit' in p.stderr, p.stderr

    # Empty selections are valid without the gate. Diagnostics always run the test.
    empty = ['analyze', '--no-config', '--build-cmd', build, '--test-cmd', 'touch ran', '--lines', 'a.c:1']
    run(*empty)
    assert (root / 'ran').is_file()
    (root / 'ran').unlink()
    run(*empty, '--report-only', '--fail-on-empty', rc=1)
    assert (root / 'ran').is_file()

    work = root / 'objects'
    work.mkdir()
    # A logical root can differ from realpath, as with /var on macOS.
    alias = work / 'project'
    alias.symlink_to(root, target_is_directory=True)
    env = dict(os.environ, TMT_WORK_DIR=str(work), TMT_PROJECT_ROOT=str(alias),
               TMT_RUNTIME_DIR=str(Path('src/runtime').resolve()), TMT_EXPORT_MUTANTS='1')
    for name in ['first', 'second']:
        (root / (name+'.c')).write_text(f'int {name}(int a) {{return a < 5;}}\n')
        subprocess.run([cli.parent / 'tmt-cc', '-c', name+'.c'], env=env, cwd=root, check=True)
    ids = set()
    for table in (work / 'objs').glob('*.sites.tsv'):
        site, = [row.split('\t') for row in table.read_text().splitlines() if row.startswith('SITE2\t')]
        ids.add(int(site[1]))
        records = [json.loads(row) for row in table.with_suffix('.jsonl').read_text().splitlines()]
        assert records and all(m['site_id'] == int(site[1]) for m in records), records
    alias.unlink()
    assert len(ids) == 2, ids
    (root / 'second.c').write_text('int second(int a){return a;}\n')
    subprocess.run([cli.parent / 'tmt-cc', '-c', 'second.c'], env=env, cwd=root, check=True)
    assert len(list((work / 'objs').glob('*.sites.jsonl'))) == 1
    old = root / 'old'
    old.write_text('BLV1\t0123456789abcdef\n')
    run('analyze', *base, '--no-config', '--parse-arg=-DBAD', '--fail-on-parse-error',
        '--write-baseline', 'old', '--replace-baseline', rc=1)
    assert old.read_text() == 'BLV1\t0123456789abcdef\n'
    source.write_text('#include <stddef.h>\n'
                      'size_t f(long wanted){return wanted > 1000 ? 1000U : (size_t)wanted;}\n'
                      'size_t g(long wanted){return wanted > 1000 ? 999U : (size_t)wanted;}\n'
                      'int main(void){return f(1000)!=1000 || g(1000)>1001;}\n')
    p = run('analyze', '--no-config', '--build-cmd', build, '--test-cmd', './app', '--format=json',
            '--lines', 'a.c:2-3', '--rule', 'comparison-boundary', '--rule', 'integer-threshold', rc=2)
    rows = json.loads(p.stdout)['findings']
    hints = [m for m in rows if m.get('likely_equivalent')]
    assert len(hints) == 2 and all(m['line'] == 2 for m in hints), rows
    assert any(m.get('witness_feasibility') == 'unknown' for m in rows), rows

    source.write_text('int f(int a){return a < 5;}\n')
    for stream in ('', '>&2'):
        cmd = f"if grep -q '<=' a.c; then (printf '%504s' x; echo 'Too many open files'; printf '%1100s' x) {stream}; exit 1; fi"
        p = run('analyze', '--source-only', '--no-config', '--build-cmd', cmd, '--test-cmd', 'true',
                '--rule', 'comparison-boundary', '--format=json', 'a.c', rc=3)
        assert 'Too many open files' in json.loads(p.stdout)['findings'][0]['detail']
    for message, expected, status in [('Too many open files', 'error', 3),
                                      ('Resource temporarily unavailable', 'error', 3),
                                      ('invalid operands', 'non-viable', 0)]:
        cmd = f"if grep -q '<=' a.c; then echo 'error: {message}' >&2; exit 1; fi"
        p = run('analyze', '--source-only', '--no-config', '--build-cmd', cmd, '--test-cmd', 'true',
                '--rule', 'comparison-boundary', '--format=json', 'a.c', rc=status)
        finding, = json.loads(p.stdout)['findings']
        assert finding['verdict'] == expected and message in finding['detail'], finding
