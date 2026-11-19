import hashlib
import subprocess
import sys
import tempfile
import threading
import unittest
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
from pathlib import Path
from unittest.mock import patch
from urllib.request import urlopen
from zipfile import ZipFile, ZipInfo

E2E = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(E2E))
from cache_sources import resolve_sources


class SourceCacheTests(unittest.TestCase):
    def setUp(self):
        scratch = E2E.parent / '.temp/null' / datetime.now().strftime('%Y%m%d_%H%M')
        scratch.mkdir(parents=True, exist_ok=True)
        self.work = Path(tempfile.mkdtemp(prefix='cache-sources-', dir=scratch))
        self.cache = self.work / 'cache'

    def make_zip(self, name, member, content=b'original'):
        path = self.work / name
        with ZipFile(path, 'w') as archive:
            info = ZipInfo(member)
            info.external_attr = 0o100755 << 16
            archive.writestr(info, content)
        return path, hashlib.sha256(path.read_bytes()).hexdigest()

    def test_empty_specs_and_offline_miss(self):
        self.assertEqual(resolve_sources({}, self.cache, False), {})
        for filename, revision in [('upstream.git', 'a' * 40), ('release.zip', 'b' * 64)]:
            with self.subTest(filename=filename), self.assertRaisesRegex(FileNotFoundError, 'offline'):
                resolve_sources({'dep': ((self.work / filename).as_uri(), revision)}, self.cache, True)
        self.assertFalse(self.cache.exists())

    def test_git_pinned_checkout_and_offline_verification(self):
        origin = self.work / 'upstream'

        def git(directory, *args):
            return subprocess.check_output(
                ['git', '-C', str(directory), '-c', 'user.email=test@example.invalid',
                 '-c', 'user.name=test', '-c', 'commit.gpgSign=false', *args], text=True,
            ).strip()

        origin.mkdir()
        git(origin, 'init', '-q')
        (origin / 'source.c').write_text('first')
        git(origin, 'add', 'source.c')
        git(origin, 'commit', '-qm', 'first')
        revision = git(origin, 'rev-parse', 'HEAD')
        (origin / 'source.c').write_text('latest')
        git(origin, 'commit', '-qam', 'latest')
        specs = {'library': (origin.as_uri(), revision)}
        checkout = self.cache / 'sources' / 'library' / revision
        self.assertEqual(resolve_sources(specs, self.cache, False), {'library': checkout})
        self.assertEqual((checkout / 'source.c').read_text(), 'first')
        origin.rename(self.work / 'unavailable')
        self.assertEqual(resolve_sources(specs, self.cache, True)['library'], checkout)
        (checkout / 'source.c').write_text('dirty')
        with self.assertRaisesRegex(ValueError, 'dirty'):
            resolve_sources(specs, self.cache, True)
        git(checkout, 'commit', '-qam', 'different commit')
        with self.assertRaisesRegex(ValueError, revision):
            resolve_sources(specs, self.cache, True)

    def test_git_rejects_branch(self):
        with self.assertRaises(ValueError):
            resolve_sources({'dep': ((self.work / 'upstream').as_uri(), 'main')}, self.cache, False)

    def test_two_manually_prefilled_zip_sources(self):
        specs = {}
        expected = {}
        for key, root, member in [('engine', 'sqlite-amalgamation-3330000', 'sqlite3.c'),
                                  ('driver', 'sqlite-src-3330000', 'test/ossfuzz.c')]:
            source, revision = self.make_zip(root + '.zip', f'{root}/{member}')
            entry = self.cache / 'sources' / key / revision
            dest = entry / root / member
            dest.parent.mkdir(parents=True)
            dest.write_bytes(b'original')
            dest.chmod(0o755)
            source.rename(entry / source.name)
            specs[key] = (source.as_uri(), revision)
            expected[key] = entry / root
        self.assertEqual(resolve_sources(specs, self.cache, True), expected)
        (expected['driver'] / 'test/ossfuzz.c').write_bytes(b'altered!')
        with self.assertRaisesRegex(ValueError, 'ossfuzz.c'):
            resolve_sources(specs, self.cache, True)

    def test_zip_failed_fetch_retry_and_tree_integrity(self):
        source, revision = self.make_zip('release.zip', 'upstream/tools/run')
        specs = {'tools': (source.as_uri(), revision)}
        entry = self.cache / 'sources/tools' / revision
        backup = source.rename(self.work / 'original.zip')
        source.write_bytes(b'incomplete')
        with self.assertRaisesRegex(ValueError, revision):
            resolve_sources(specs, self.cache, False)
        self.assertFalse(entry.exists())
        source.rename(self.work / 'incomplete.zip')
        backup.rename(source)
        root = resolve_sources(specs, self.cache, False)['tools']
        self.assertEqual(root, entry / 'upstream')
        script = root / 'tools/run'
        self.assertEqual(script.stat().st_mode & 0o111, 0o111)
        extra = root / 'extra.c'
        extra.touch()
        with self.assertRaisesRegex(ValueError, 'extra.c'):
            resolve_sources(specs, self.cache, True)
        extra.rename(self.work / 'extra.c')
        script.rename(self.work / 'absent')
        with self.assertRaisesRegex(ValueError, 'run'):
            resolve_sources(specs, self.cache, True)
        script.symlink_to(self.work / 'absent')
        with self.assertRaisesRegex(ValueError, 'run'):
            resolve_sources(specs, self.cache, True)
        (entry / source.name).write_bytes(b'corrupt archive')
        with self.assertRaisesRegex(ValueError, revision):
            resolve_sources(specs, self.cache, True)

    def test_zip_requires_one_top_directory(self):
        source, _ = self.make_zip('multi.zip', 'first/code')
        with ZipFile(source, 'a') as archive:
            archive.writestr('second/code', b'second')
        revision = hashlib.sha256(source.read_bytes()).hexdigest()
        with self.assertRaisesRegex(ValueError, 'top-level'):
            resolve_sources({'dep': (source.as_uri(), revision)}, self.cache, False)
        self.assertFalse((self.cache / 'sources/dep' / revision).exists())

    def test_concurrent_fetch_publishes_only_complete_entry(self):
        source, revision = self.make_zip('dep.zip', 'dep/source.c')
        specs = {'dep': (source.as_uri(), revision)}
        entry = self.cache / 'sources/dep' / revision
        started = threading.Event()
        release = threading.Event()

        def fetch(url):
            started.set()
            if not release.wait(10):
                raise TimeoutError('waiting for concurrent cache reader')
            return urlopen(url)

        with patch('cache_sources.urlopen', side_effect=fetch) as download, ThreadPoolExecutor(2) as pool:
            first = pool.submit(resolve_sources, specs, self.cache, False)
            try:
                self.assertTrue(started.wait(10))
                self.assertFalse(entry.exists())
                second = pool.submit(resolve_sources, specs, self.cache, False)
            finally:
                release.set()
            for future in (first, second):
                root = future.result(timeout=10)['dep']
                self.assertEqual(root, entry / 'dep')
                self.assertEqual((root / 'source.c').read_bytes(), b'original')
        download.assert_called_once()


if __name__ == '__main__':
    unittest.main()
