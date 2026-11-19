"""Resolve pinned Git and ZIP sources in a shared POSIX cache."""

import fcntl
import hashlib
import os
import re
import shutil
import stat
import subprocess
import tempfile
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import urlopen
from zipfile import ZipFile


def _git(entry, *args):
    return subprocess.check_output(['git', '--no-optional-locks', '-C', entry, *args], text=True).strip()


def _checkout(entry, revision, url):
    if url is not None:
        _git(entry, 'init', '--quiet')
        _git(entry, 'remote', 'add', 'origin', url)
        _git(entry, 'fetch', '--quiet', '--no-tags', '--depth=1', 'origin', revision)
        _git(entry, 'checkout', '--quiet', '--detach', revision)
    if not (entry / '.git').exists() or _git(entry, 'rev-parse', 'HEAD') != revision:
        raise ValueError(f'{entry}: expected Git commit {revision}')
    if _git(entry, 'status', '--porcelain=v1', '--untracked-files=normal', '--ignored=matching'):
        raise ValueError(f'{entry}: dirty Git checkout at {revision}')
    return Path('.')


def _zip_layout(archive):
    files = {}
    directories = set()
    for member in archive.infolist():
        path = Path(member.filename)
        if not path.parts or path.is_absolute() or '..' in path.parts:
            raise ValueError(f'unsafe ZIP member: {member.filename}')
        kind = stat.S_IFMT(member.external_attr >> 16)
        if kind not in (0, stat.S_IFDIR if member.is_dir() else stat.S_IFREG):
            raise ValueError(f'unsupported ZIP member: {path}')
        directories.update(path.parents)
        if member.is_dir():
            directories.add(path)
        elif path in files:
            raise ValueError(f'duplicate ZIP file: {path}')
        else:
            files[path] = member
    directories.discard(Path('.'))
    roots = {path for path in directories if len(path.parts) == 1}
    if len(roots) != 1 or any(len(path.parts) == 1 for path in files) or files.keys() & directories:
        raise ValueError('ZIP must contain a single top-level directory')
    return roots.pop(), directories, files


def _zip_source(entry, name, revision, url):
    package = entry / name
    if url is not None:
        with urlopen(url) as source, package.open('xb') as target:
            shutil.copyfileobj(source, target)
    with package.open('rb') as raw:
        if hashlib.file_digest(raw, 'sha256').hexdigest() != revision:
            raise ValueError(f'{package}: expected SHA256 {revision}')
        with ZipFile(raw) as archive:
            root, directories, files = _zip_layout(archive)
            if url is not None:
                archive.extractall(entry)
                for path, member in files.items():
                    executable = (member.external_attr >> 16) & 0o111
                    if executable:
                        target = entry / path
                        target.chmod(target.stat().st_mode | executable)
            actual = {path.relative_to(entry) for path in entry.rglob('*')}
            expected = directories | files.keys() | {Path(name)}
            if actual != expected:
                raise ValueError(f'{entry}: ZIP tree differs at {min(actual ^ expected)}')
            for path in directories:
                if not stat.S_ISDIR((entry / path).lstat().st_mode):
                    raise ValueError(f'{entry / path}: expected ZIP directory')
            for path, member in files.items():
                target = entry / path
                mode = target.lstat().st_mode
                if not stat.S_ISREG(mode) or (mode & 0o111) != ((member.external_attr >> 16) & 0o111):
                    raise ValueError(f'{target}: wrong ZIP file type or executable mode')
                with target.open('rb') as disk, archive.open(member) as packed:
                    if hashlib.file_digest(disk, 'sha256').digest() != hashlib.file_digest(packed, 'sha256').digest():
                        raise ValueError(f'{target}: content differs from pinned ZIP')
    return root


def _resolve(key, url, revision, cache, offline):
    if not key or key in ('.', '..') or key != Path(key).name:
        raise ValueError(f'invalid source key: {key!r}')
    name = Path(urlsplit(url).path).name
    zipped = name.lower().endswith('.zip')
    if not re.fullmatch(r'[0-9a-f]{64}' if zipped else r'[0-9a-f]{40}', revision):
        raise ValueError(f'{key}: expected a full pinned {"SHA256" if zipped else "Git SHA"}, got {revision!r}')

    parent = cache / 'sources' / key
    entry = parent / revision
    if not offline:
        parent.mkdir(parents=True, exist_ok=True)
    elif not parent.is_dir():
        raise FileNotFoundError(f'offline source missing: {entry}')
    lock = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        present = entry.exists()
        if not present and offline:
            raise FileNotFoundError(f'offline source missing: {entry}')
        work = entry if present else Path(tempfile.mkdtemp(prefix=f'.{revision}.', dir=parent))
        remote = None if present else url
        root = _zip_source(work, name, revision, remote) if zipped else _checkout(work, revision, remote)
        if not present:
            work.rename(entry)
        return entry / root
    finally:
        os.close(lock)


def resolve_sources(specs: dict[str, tuple[str, str]], cache: Path, offline: bool) -> dict[str, Path]:
    """Return verified checkout/package roots for just the requested dependencies."""
    return {key: _resolve(key, url, revision, cache, offline) for key, (url, revision) in specs.items()}
