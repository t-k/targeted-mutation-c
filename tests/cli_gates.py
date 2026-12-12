"""CLI scan gates, build diagnostics and replay limits."""
import csv
import json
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
            assert isinstance(record['site_id'], int)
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
