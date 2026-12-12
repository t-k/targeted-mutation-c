"""Regression checks for report lookup, quality gates, Git scope and checkpoint reuse."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

tool = Path(sys.argv.pop(1)).resolve()
source = 'int f(int x) { return x >= 18; }\nint main(void) { return !f(18); }\n'


class Review(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.project = self.root / 'sub'
        self.project.mkdir()
        self.file = self.project / 'x.c'
        self.file.write_text(source)

    def cli(self, *args, rc=0, data=None):
        p = subprocess.run([tool, *args], input=data, text=True, capture_output=True, cwd=self.root)
        self.assertEqual(p.returncode, rc, (args, p.stdout, p.stderr))
        return p.stdout if not rc else p.stderr

    def test_score(self):
        for value in ('', 'invalid', '90x', 'nan', 'inf', '1e999', '-0.1', '100.1', '0', '75.5', '100'):
            rc = 0 if value in ('0', '75.5', '100') else 1
            (self.root / 'score.toml').write_text(f'min_score = {value}\n')
            for flags in [('--min-score', value), ('--config', 'score.toml')]:
                with self.subTest(value=value, flags=flags):
                    out = self.cli('list', '--dir', 'sub', *flags, rc=rc)
                    if rc:
                        self.assertIn('min-score' if flags[0] == '--min-score' else 'min_score', out)

    def test_explain(self):
        with open('verification/pict/review.tsv') as rows:
            for fmt, query, mode, path in list(csv.reader(rows, delimiter='\t'))[1:]:
                name = 'x.c' if path == 'simple' else 'a:"}\\{.c'
                hit = dict(id='abc123', file=name, line=5, original='"}{', replacement='}')
                items = [dict(hit, id='abc1234', file='sub/' + name), hit]
                if query == 'location':
                    items.insert(0, dict(hit, id='other', line=50))
                target = dict(id='abc123', location=name + ':5', file=name, absent=name + ':6')[query]
                data = (json.dumps(dict(scan=dict(file=name), findings=items), indent=2)
                        if fmt == 'json' else '\n'.join(map(json.dumps, [dict(type='summary')] + items)))
                (self.root / 'report').write_text(data)
                args = ['--from', 'report'] if mode == 'report' else []
                with self.subTest(fmt=fmt, target=target):
                    result = self.cli('explain', target, *args, rc=int(query == 'absent'),
                                      data=None if args else data)
                    if query != 'absent':
                        self.assertEqual(json.loads(result), hit)

    def test_since(self):
        def git(*args):
            subprocess.run(['git', *args], cwd=self.root, check=True)
        git('init', '-q')
        (self.root / 'x.c').write_text(source)
        self.file.write_text(source.replace('>=', '>'))
        git('add', '.')
        git('-c', 'user.name=test', '-c', 'user.email=test@example.com', 'commit', '-qm', 'base')
        self.file.write_text(source)
        for directory, path in [('.', 'sub/x.c'), ('sub', 'x.c')]:
            r = json.loads(self.cli('list', '--dir', directory, '--since', 'HEAD', '--format', 'json'))
            self.assertEqual({(m['file'], m['line']) for m in r['findings']}, {(path, 1)})
        r = json.loads(self.cli('analyze', '--dir', 'sub', '--source-only', '--since', 'HEAD',
                                '--undo-changes', '--rule', 'pr-revert', '--build-cmd', '$CC x.c -o app',
                                '--test-cmd', './app', '--format', 'json', 'x.c'))
        self.assertEqual([m['verdict'] for m in r['findings']], ['killed'])

    def test_mode(self):
        flag = self.project / 'flag'
        flag.touch(mode=0o600)
        args = ['analyze', '--dir', 'sub', '--source-only', '--lines', 'x.c:1',
                '--build-cmd', '$CC x.c -o app', '--test-cmd', './app || test -x flag', '--format', 'json']
        saved = args + ['--checkpoint', 'saved']
        self.cli(*saved, '--write-baseline', 'known', rc=2)
        self.cli(*saved, '--baseline', 'known')
        flag.chmod(0o700)
        self.assertIn('fingerprint mismatch', self.cli(*saved, '--baseline', 'known', rc=1))
        self.cli(*saved, '--baseline', 'known', '--checkpoint-reset-on-mismatch', rc=2)
        self.cli(*args, '--baseline', 'known', rc=2)


if __name__ == '__main__':
    unittest.main()
