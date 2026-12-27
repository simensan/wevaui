"""The Chrome behaviour runner notices an answer that is not the recorded one."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('run_chrome_checks', ROOT / 'Tools/oracle/run_chrome_checks.py')
RUNNER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(RUNNER)


class ChromeAnswers(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.root = Path(self.dir.name)

    def run_with(self, *flags, answer='1', fail_first=False, out='out'):
        """One script whose receipt says `answer`, through the real main()."""
        calls, left_over = [], []
        self.left_over = left_over

        def child(cmd, cwd, **_):
            calls.append(cmd)
            left_over.extend(os.listdir(cwd))
            text = json.dumps({'browser': 'Chrome/%d.0' % len(calls), 'at': cwd, 'answer': answer})
            Path(cwd, 'check_x_chrome.json').write_text(text, encoding='utf-8')
            return mock.Mock(returncode=1 if fail_first and len(calls) == 1 else 0, stdout='', stderr='')
        argv = ['run', '--out', str(self.root / out), '--answers', str(self.root / 'answers.json'),
                '--known-failing', '', '--chrome', 'chrome', '--jobs', '2', *flags]
        printed = io.StringIO()
        with mock.patch.object(RUNNER.glob, 'glob', self.glob), mock.patch.object(RUNNER.subprocess, 'run', child), \
                mock.patch.object(RUNNER, 'argv_for', lambda *a: ['x']), mock.patch('sys.argv', argv), \
                contextlib.redirect_stdout(printed), mock.patch.object(RUNNER.os.path, 'relpath', lambda p, _: p):
            return RUNNER.main(), printed.getvalue(), len(calls)

    real_glob = staticmethod(RUNNER.glob.glob)

    def glob(self, pattern, **options):
        if os.path.dirname(pattern) == RUNNER.HERE:
            return ['check_x_chrome.cjs'] if pattern.endswith('.cjs') else []
        return self.real_glob(pattern, **options)

    def test_changed_answer(self):
        self.assertEqual(self.run_with('--record')[0], 0)
        # Another folder and another browser version are the same answer.
        code, text, _ = self.run_with('--strict', out='elsewhere')
        self.assertEqual((code, 'changed' in text), (0, False))
        code, text, _ = self.run_with(answer='2')
        self.assertEqual((code, 'answers changed: check_x_chrome.cjs' in text), (0, True))
        self.assertEqual(self.run_with('--strict', answer='2')[0], 1)

    def test_failure_beside_others_is_run_again_alone(self):
        code, _, calls = self.run_with(fail_first=True)
        self.assertEqual((code, calls), (0, 2))
        self.assertEqual(self.left_over, [])  # The second attempt found no receipt in its way.

    def test_only_this_scripts_outputs_are_cleared(self):
        out = self.root / 'out'
        (out / 'check_x_chrome-captures').mkdir(parents=True)
        for name in ('check_x_chrome-captures/a.png', 'check_x_chrome.cjs.log', 'check_xy_chrome.json', 'notes.txt'):
            (out / name).write_text('old', encoding='utf-8')
        self.assertEqual(self.run_with()[0], 0)
        self.assertEqual(sorted(self.left_over), ['check_xy_chrome.json', 'notes.txt'])


if __name__ == '__main__':
    unittest.main()
