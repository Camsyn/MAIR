import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from metrics.measure import perf_metrics, static_metrics


FIXTURES = Path(__file__).parent / 'fixtures' / 'metrics'


def scratch():
    root = Path(__file__).resolve().parents[2] / '.temp/null' / datetime.now().strftime('%Y%m%d_%H%M')
    root.mkdir(parents=True, exist_ok=True)
    return Path(tempfile.mkdtemp(prefix='metrics-', dir=root))


class StaticMetricsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if 'LLVM_BIN' in os.environ:
            cls.llvm = Path(os.environ['LLVM_BIN']).resolve()
        else:
            objdump = shutil.which('llvm-objdump')
            if not objdump:
                raise RuntimeError('set LLVM_BIN to the LLVM toolchain bin directory')
            cls.llvm = Path(objdump).parent
        cls.root = scratch()
        cls.build = cls.root / 'project build'
        cls.build.mkdir()
        cls.binary = cls.build / 'target'

        def clang(*args, source=None):
            subprocess.run([cls.llvm / 'clang', *args], cwd=cls.build, input=source, text=True, check=True)

        clang('-g', '-O1', '-ffunction-sections', '-fsanitize=thread', '-c', FIXTURES / 'atomics.c', '-o', 'sites.o')
        clang('-x', 'c', '-c', '-', '-o', 'unselected.o', source='extern void __tsan_read1(void*); void other(void *p){__tsan_read1(p);}')
        subprocess.run([cls.llvm / 'llvm-ar', 'rcs', 'project.a', 'sites.o', 'unselected.o'], cwd=cls.build, check=True)
        clang('-x', 'c', '-c', '-', '-o', '../runtime.o', source='extern void __tsan_read1(void*); void noise(void *p){__tsan_read1(p);}')
        clang('-c', FIXTURES / 'main.c', '-o', 'main.o')
        clang('-fuse-ld=lld', '-fsanitize=thread', '-Wl,-Map,target.map,--gc-sections', 'main.o', 'project.a', '../runtime.o', '-o', cls.binary)

    def test_only_linked_project_text_relocations(self):
        metrics = static_metrics(self.binary, self.build, self.llvm)
        elf = subprocess.check_output([self.llvm / 'llvm-readobj', '--sections', '--elf-output-style=JSON', self.binary])
        sections = [row['Section'] for row in json.loads(elf)[0]['Sections']]
        text_bytes = next(section['Size'] for section in sections if section['Name']['Name'] == '.text')
        self.assertEqual(metrics, dict(binary_bytes=self.binary.stat().st_size, text_bytes=text_bytes, static_check_refs=6))

    def test_single_asan_read_and_genuine_zero(self):
        for sanitizer, expected in [([], 0), (['-fsanitize=address'], 1)]:
            with self.subTest(sanitizer=sanitizer):
                build = scratch()
                clang = self.llvm / 'clang'
                subprocess.run([clang, *sanitizer, '-O1', '-x', 'c', '-c', '-', '-o', 'main.o'], cwd=build,
                               input='int main(int argc, char **argv) { return argv[argc - 1] != 0; }', text=True, check=True)
                subprocess.run([clang, *sanitizer, '-fuse-ld=lld', '-Wl,-Map,target.map', 'main.o', '-o', 'target'],
                               cwd=build, check=True)
                self.assertEqual(static_metrics(build / 'target', build, self.llvm)['static_check_refs'], expected)

    def test_unreadable_link_input_is_fatal(self):
        copied = scratch() / 'copy'
        shutil.copytree(self.build, copied)
        (copied / 'project.a').write_bytes(b'broken object')
        with self.assertRaises((ValueError, RuntimeError, subprocess.CalledProcessError)):
            static_metrics(copied / 'target', copied, self.llvm)

    def test_wrong_link_map_is_fatal(self):
        copied = scratch()
        (copied / 'target.map').write_text('Linker script and memory map\n')
        with self.assertRaises(ValueError):
            static_metrics(self.binary, copied, self.llvm)


class PerfMetricsTests(unittest.TestCase):
    def setUp(self):
        self.root = scratch()
        self.log = self.root / 'perf.log'
        self.env = {**os.environ, 'PATH': str(self.root)}

    def test_missing_perf_still_checks_workload(self):
        result = perf_metrics(['/bin/echo', 'executed'], self.root, self.env, self.log)
        self.assertEqual(result['status'], 'unavailable')
        self.assertIsNone(result['instructions'])
        self.assertIn('perf', result['reason'])
        self.assertIn('executed', self.log.read_text())
        with self.assertRaises(subprocess.CalledProcessError):
            perf_metrics(['/bin/false'], self.root, self.env, self.log)

    def fake_perf(self):
        fake = self.root / 'perf'
        fake.write_text(f'#!{sys.executable}\n' + (FIXTURES / 'fake_perf.py').read_text())
        fake.chmod(0o755)

    def test_permission_failure_checks_workload(self):
        self.fake_perf()
        self.env['PROBE_ERROR'] = 'No permission to enable instructions event.'
        result = perf_metrics(['/bin/true'], self.root, self.env, self.log)
        self.assertEqual(result['status'], 'unavailable')
        self.assertIn('permission', result['reason'].lower())
        with self.assertRaises(subprocess.CalledProcessError):
            perf_metrics(['/bin/false'], self.root, self.env, self.log)

    def test_partial_counters_and_workload_stderr_are_separate(self):
        self.fake_perf()
        command = ['/bin/sh', '-c', 'echo "999;;branches;" >&2; echo ran >> marker']
        result = perf_metrics(command, self.root, self.env, self.log)
        self.assertEqual((self.root / 'marker').read_text(), 'ran\n')
        self.assertEqual((result['status'], result['instructions'], result['branches']), ('partial', 0, 12))
        self.assertIsNone(result['cache_misses'])
        self.assertIn('not supported', result['reason'])

    def test_failure_even_with_valid_counter_rows(self):
        self.fake_perf()
        with self.assertRaises(subprocess.CalledProcessError) as error:
            perf_metrics(['/bin/sh', '-c', 'echo failed >&2; exit 19'], self.root, self.env, self.log)
        self.assertEqual(error.exception.returncode, 19)
        self.assertIn('failed', self.log.read_text())

    def test_all_counters_and_invalid_collection(self):
        self.fake_perf()
        self.env['ALL_SUPPORTED'] = '1'
        result = perf_metrics(['/bin/true'], self.root, self.env, self.log)
        self.assertEqual(result, dict(status='ok', reason=None, instructions=0, branches=12,
                                      branch_misses=2, cache_references=9, cache_misses=3))
        self.env['MISSING_ROW'] = '1'
        with self.assertRaisesRegex(ValueError, 'missing perf stat rows'):
            perf_metrics(['/bin/true'], self.root, self.env, self.log)
        self.env['PROBE_ERROR'] = 'event parser broke'
        with self.assertRaises(subprocess.CalledProcessError):
            perf_metrics(['/bin/true'], self.root, self.env, self.log)
