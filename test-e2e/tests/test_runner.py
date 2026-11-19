import subprocess
import sys
import unittest
from pathlib import Path

SUITE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SUITE))
from runner import LEVELS, compiler_levels


class RunnerTests(unittest.TestCase):
    def test_last_optimization_flag_is_effective(self):
        for opt in LEVELS:
            self.assertEqual(compiler_levels([['cc', '-O2', '-c', 'sample.c', '-' + opt]], opt), 1)
        with self.assertRaisesRegex(ValueError, 'Expected -O0'):
            compiler_levels(['cc -O0 -O2 -c sample.c'], 'O0')
        with self.assertRaisesRegex(ValueError, 'No C/C\\+\\+'):
            compiler_levels(['cc -o exe file.o'], 'Og')

    def test_list_only_reads_recipes(self):
        command = [SUITE / 'run', '--list', '--cache-dir', '/dev/null/unused']
        names = subprocess.check_output(command, cwd='/', text=True).splitlines()
        self.assertEqual(names, ['7zip', 'jsoncpp', 'libpng', 'libxml2', 're2', 'sqlite3'])

    def test_reject_cache_inside_suite(self):
        command = [SUITE / 'run', '--case', 'libpng', '--cache-dir', SUITE / 'cases' / 'cache']
        result = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn('cache directory separate from test-e2e', result.stderr)
