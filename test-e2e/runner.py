import argparse
import fcntl
import hashlib
import importlib.util
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path

from cache_sources import resolve_sources
from report import render


SUITE = Path(__file__).resolve().parent
ROOT = SUITE.parent
LEVELS = ('O0', 'O1', 'O2', 'O3', 'Og')


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def write_json(path, data):
    draft = path.with_suffix('.tmp')
    draft.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')
    draft.replace(path)


def recipe_files(case_dir):
    return {str(path.relative_to(case_dir)): digest(path) for path in sorted(case_dir.rglob('*'))
            if path.is_file() and '__pycache__' not in path.parts}


def load_recipe(case):
    path = SUITE / 'cases' / case / 'recipe.py'
    files = recipe_files(path.parent)
    spec = importlib.util.spec_from_file_location('recipe_' + case, path)
    recipe = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(recipe)
    recipe.files = files
    return recipe


def compiler_levels(commands, opt):
    count = 0
    for command in commands:
        flags = shlex.split(command) if isinstance(command, str) else command
        if '-c' not in flags:
            continue
        levels = [flag for flag in flags if re.fullmatch(r'-O(?:[0-9]+|[sgz]|fast)?', flag)]
        if levels[-1:] != ['-' + opt]:
            raise ValueError(f'Expected -{opt}, found {levels} in {shlex.join(flags)}')
        count += 1
    if not count:
        raise ValueError('No C/C++ compile commands found')
    return count


class Build:
    def __init__(self, case_dir, sources, build_dir, opt, sanitizer, variant, jobs, llvm_bin):
        self.case_dir, self.sources, self.build_dir = case_dir, sources, build_dir
        self.opt, self.sanitizer, self.variant = opt, sanitizer, variant
        self.jobs, self.llvm_bin = jobs, llvm_bin
        self.cc, self.cxx = ROOT / 'build/xclang', ROOT / 'build/xclang++'
        self.cflags = f'-{opt} -g -{sanitizer}'
        if variant == 'mair':
            self.cflags += ' -mair-stats'
        self.cxxflags = self.cflags + ' -stdlib=libc++'
        self.ldflags = f'-{sanitizer} -fuse-ld=lld -Wl,-Map,target.map'
        self.env = os.environ.copy()
        self.env.pop('MAIR', None)
        if variant == 'mair':
            self.env['MAIR'] = '1'
        self.env.update(X_CC=str(llvm_bin / 'clang'), X_CXX=str(llvm_bin / 'clang++'),
                        XSAN_PATH=str(ROOT / 'build'), CCACHE_DISABLE='1', LC_ALL='C')
        self.log = build_dir / 'build.log'

    def run(self, argv, cwd=None):
        with self.log.open('ab') as stream:
            stream.write(('$ ' + shlex.join(map(str, argv)) + '\n').encode())
            stream.flush()
            subprocess.run(argv, cwd=cwd or self.build_dir, env=self.env, check=True,
                           stdout=stream, stderr=subprocess.STDOUT)

    def cmake(self, source_path, target, options=None):
        options = dict(options or {})
        options.update(CMAKE_C_COMPILER=self.cc, CMAKE_CXX_COMPILER=self.cxx,
                       CMAKE_C_FLAGS=self.cflags, CMAKE_CXX_FLAGS=self.cxxflags,
                       CMAKE_EXE_LINKER_FLAGS=self.ldflags, CMAKE_BUILD_TYPE='',
                       CMAKE_EXPORT_COMPILE_COMMANDS='ON')
        self.run(['cmake', '-S', source_path, '-B', self.build_dir, '-G', 'Ninja',
                  *(f'-D{key}={value}' for key, value in options.items())])
        targets = [target] if isinstance(target, str) else target
        self.run(['cmake', '--build', self.build_dir, '--parallel', str(self.jobs), '--target', *targets])


def tool_identity(llvm_bin):
    paths = [ROOT / 'build/xclang', ROOT / 'build/patch/libclang-patch.so',
             llvm_bin / 'clang', llvm_bin / 'clang++', llvm_bin / 'ld.lld',
             *(path for prefix in ('asan', 'tsan') for path in sorted((ROOT / 'build/lib').glob(f'*/libclang_rt.{prefix}*.a'))),
             *(ROOT / 'build/pass' / name for name in ('ASanInstPass.so', 'TSanInstPass.so'))]
    return {str(path): digest(path) for path in paths}


def prepare_build(case, recipe, args, sources, identity, opt, san, variant):
    case_dir = SUITE / 'cases' / case
    config = dict(case=case, opt=opt, sanitizer=san, variant=variant, sources=recipe.SOURCES,
                  toolchain=identity, runner=digest(Path(__file__)),
                  recipe=recipe.files)
    if recipe_files(case_dir) != recipe.files:
        raise ValueError(f'Case changed during the run: {case_dir}')
    key = hashlib.sha256(json.dumps(config, sort_keys=True).encode()).hexdigest()[:16]
    build_dir = args.cache_dir / 'builds' / case / opt / san / variant / key
    build_dir.mkdir(parents=True, exist_ok=True)
    ctx = Build(case_dir, sources, build_dir, opt, san, variant, args.jobs, args.llvm_bin)
    binary = build_dir / recipe.BINARY
    state = build_dir / 'verified.json'
    print(f'{case} {opt} {san}/{variant}  {build_dir}', file=sys.stderr, flush=True)
    with (build_dir / 'build.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if state.is_file():
            verified = json.loads(state.read_text())
            if digest(binary) != verified['binary_sha256'] or not (build_dir / 'target.map').is_file():
                raise ValueError(f'Cached build differs from {state}')
            return ctx, verified
        print(f'  compiling, log {ctx.log}', file=sys.stderr, flush=True)
        recipe.build(ctx)
        if recipe_files(case_dir) != recipe.files:
            raise ValueError(f'Case changed during the build: {case_dir}')
        database = build_dir / 'compile_commands.json'
        if database.exists():
            commands = [entry.get('arguments') or entry['command'] for entry in json.loads(database.read_text())]
        else:
            commands = [line for line in ctx.log.read_text(errors='replace').splitlines()
                        if ' -c ' in line and 'xclang' in line and not line.startswith('$ ')]
        config['compile_commands_checked'] = compiler_levels(commands, opt)
        stats = ctx.log.read_text(errors='replace')
        active = variant == 'mair' and opt != 'O0'
        if bool(re.search(r'^  functions [1-9]', stats, re.M)) != active:
            raise ValueError(f'Unexpected MAIR activity for {case}/{opt}/{san}/{variant}, see {ctx.log}')
        symbols = subprocess.check_output(['nm', binary], text=True)
        if not re.search(rf'\b__{san}_init$', symbols, re.M):
            raise ValueError(f'Missing {san} runtime in {binary}')
        config['binary_sha256'] = digest(binary)
        config['mair_status'] = 'active' if active else 'disabled-at-O0' if variant == 'mair' else 'baseline'
        write_json(state, config)
    return ctx, config


def workload_dir(run_dir, label):
    path = run_dir / label
    path.mkdir(parents=True)
    return path


def invoke(recipe, ctx, folder):
    argv = list(map(str, recipe.command(ctx, folder)))
    write_json(folder / 'command.json', argv)
    with (folder / 'workload.log').open('wb') as stream:
        start = time.perf_counter_ns()
        subprocess.run(argv, env=ctx.env, cwd=folder, stdout=stream, stderr=subprocess.STDOUT, check=True)
        return time.perf_counter_ns() - start


def measure_pair(case, recipe, args, sources, tools, opt, san, run_dir):
    pair = []
    for variant in args.variant:
        ctx, config = prepare_build(case, recipe, args, sources, tools, opt, san, variant)
        dest = run_dir / case / opt / san / variant
        check_dir = workload_dir(dest, 'check')
        ctx.log = check_dir / 'oracle.log'
        if hasattr(recipe, 'check'):
            recipe.check(ctx, check_dir)
        invoke(recipe, ctx, check_dir)
        binary = ctx.build_dir / recipe.BINARY
        from metrics.measure import perf_metrics, static_metrics
        record = dict(case=case, opt=opt, sanitizer=san, variant=variant,
                      mair_status=config['mair_status'], wall_ns=[], build=str(ctx.build_dir),
                      binary_sha256=config['binary_sha256'], **static_metrics(binary, ctx.build_dir, args.llvm_bin))
        write_json(dest / 'config.json', config)
        pair.append((ctx, dest, record))
    for index in range(args.repeat):
        for ctx, dest, record in (reversed(pair) if index % 2 else pair):
            record['wall_ns'].append(invoke(recipe, ctx, workload_dir(dest, f'sample-{index + 1}')))
    for ctx, dest, record in pair:
        folder = workload_dir(dest, 'perf')
        record['perf'] = perf_metrics(list(map(str, recipe.command(ctx, folder))), folder, ctx.env, folder / 'perf.log')
    return [record for _, _, record in pair]


def positive(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError('expected a positive integer')
    return number


def main():
    cases = sorted(path.parent.name for path in (SUITE / 'cases').glob('*/recipe.py'))
    parser = argparse.ArgumentParser(description='Compare sanitizer builds on fixed end-to-end workloads.')
    parser.add_argument('--list', action='store_true', help='list cases without accessing the cache')
    parser.add_argument('--case', nargs='+', choices=cases)
    parser.add_argument('--opt', nargs='+', choices=LEVELS, default=['O2'])
    parser.add_argument('--sanitizer', nargs='+', choices=['asan', 'tsan'], default=['asan', 'tsan'])
    parser.add_argument('--variant', nargs='+', choices=['baseline', 'mair'], default=['baseline', 'mair'])
    parser.add_argument('--cache-dir', type=Path, default=ROOT / '.cache/test-e2e')
    parser.add_argument('--offline', action='store_true')
    parser.add_argument('--jobs', type=positive, default=min(8, os.cpu_count() or 1))
    parser.add_argument('--repeat', type=positive, default=5)
    parser.add_argument('--llvm-bin', type=Path, default=Path(os.getenv('LLVM_BIN', '/home/camsyn/kits/llvm/23/bin')))
    args = parser.parse_args()
    if args.list:
        print('\n'.join(cases))
        return 0
    if not args.case:
        parser.error('select one or more cases with --case')
    for field in ('case', 'opt', 'sanitizer', 'variant'):
        setattr(args, field, list(dict.fromkeys(getattr(args, field))))
    args.cache_dir = args.cache_dir.expanduser().resolve()
    args.llvm_bin = args.llvm_bin.expanduser().resolve()
    if args.cache_dir.is_relative_to(SUITE) or SUITE.is_relative_to(args.cache_dir):
        parser.error('select a cache directory separate from test-e2e')
    runs = args.cache_dir / 'runs'
    runs.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(dir=runs, prefix=datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ-')))
    print(f'Run directory: {run_dir}', file=sys.stderr, flush=True)
    manifest = dict(status='running', cases=args.case, levels=args.opt, sanitizers=args.sanitizer,
                    variants=args.variant, repeats=args.repeat, cache=str(args.cache_dir), llvm_bin=str(args.llvm_bin))
    write_json(run_dir / 'manifest.json', manifest)
    records = []
    try:
        tools = tool_identity(args.llvm_bin)
        for case in args.case:
            recipe = load_recipe(case)
            sources = resolve_sources(recipe.SOURCES, args.cache_dir, args.offline)
            for opt in args.opt:
                for san in args.sanitizer:
                    records.extend(measure_pair(case, recipe, args, sources, tools, opt, san, run_dir))
                    write_json(run_dir / 'results.json', records)
        report = render(records)
        (run_dir / 'summary.md').write_text(report)
    except (Exception, KeyboardInterrupt) as error:
        manifest.update(status='failed', error=f'{type(error).__name__}: {error}')
        write_json(run_dir / 'manifest.json', manifest)
        raise SystemExit(f'{error}\nRun directory: {run_dir}') from error
    manifest['status'] = 'passed'
    write_json(run_dir / 'manifest.json', manifest)
    print(report)
    return 0
