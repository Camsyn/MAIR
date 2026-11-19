import os
import re
import shlex
import sys


SOURCES = {'7zip': ('https://github.com/mcmilk/7-Zip.git', 'bd76c3ce3f8a4804274080e840d6a062454a7c73')}
BINARY = '7zz'


def build(ctx):
    source = ctx.sources['7zip'] / 'CPP/7zip/Bundles/Alone2'
    output = os.path.relpath(ctx.build_dir.resolve(), source.resolve())
    if not re.fullmatch(r'[\w./+-]+', output):
        raise ValueError(f'7zip needs Make-safe relative object paths under the cache root: {output!r}')
    ctx.run([
        'make', '-f', ctx.case_dir / 'build.mk', '-j', str(ctx.jobs), 'all',
        f'O={output}', f'CC={shlex.quote(str(ctx.cc))}',
        f'CXX={shlex.quote(str(ctx.cxx))}', 'DEBUG_BUILD=1',
        f'CFLAGS_BASE2={ctx.cflags}', f'CXXFLAGS_BASE2={ctx.cxxflags}',
        f'CFLAGS_BASE_LIST=-c -{ctx.opt}',
        f'LDFLAGS={ctx.ldflags} -stdlib=libc++',
        'LFLAGS_NOEXECSTACK=-z noexecstack',
    ], cwd=source)


def command(ctx, run_dir):
    return [sys.executable, ctx.case_dir / 'workload.py', ctx.build_dir / BINARY]
