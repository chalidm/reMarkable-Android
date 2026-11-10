# SPDX-License-Identifier: GPL-3.0-or-later
"""Checkpoint instrumentation must preserve script results and avoid loop floods."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

class RuntimeTrace(unittest.TestCase):
    def exercise(self, source):
        with tempfile.TemporaryDirectory(prefix='rm-support-trace-') as directory:
            root = Path(directory)
            script = root / 'original'; script.write_text(source)
            trace = root / 'trace'
            wrapper = (ROOT/'kernel/support/runtime-trace.sh').read_text().replace(
                '/usr/lib/remarkable-android/runtime-prepare', str(script)).replace(
                '> /dev/kmsg', '>> '+str(trace))
            p = subprocess.run(['bash', '-s', '--', 'SECRET-ARGUMENT'], input=wrapper,
                               capture_output=True, text=True, timeout=10)
            return p, trace.read_text()

    def test_loops_do_not_flood_and_exit_status_is_preserved(self):
        p, trace = self.exercise('set -eu\nfor ((i=0; i<5000; i++)); do :; done\nprintf "unchanged output\\n"\nexit 42\n')
        self.assertEqual(p.returncode, 42)
        self.assertEqual(p.stdout, 'unchanged output\n')
        self.assertLess(len(trace.splitlines()), 100)
        self.assertIn('rm_support_runtime_exit: status=42', trace)
        self.assertNotIn('SECRET-ARGUMENT', trace)

    def test_errexit_is_not_swallowed_by_logging(self):
        p, trace = self.exercise('set -eu\nfalse\necho unreachable\n')
        self.assertEqual(p.returncode, 1)
        self.assertNotIn('unreachable', p.stdout)
        self.assertIn('rm_support_runtime_error: status=1 line=2', trace)
        self.assertIn('rm_support_runtime_exit: status=1', trace)

    def test_normal_success_is_unchanged(self):
        p, trace = self.exercise('set -eu\nprintf "normal\\n"\n')
        self.assertEqual(p.returncode, 0)
        self.assertEqual(p.stdout, 'normal\n')
        self.assertIn('rm_support_runtime_exit: status=0', trace)

if __name__ == '__main__': unittest.main()
