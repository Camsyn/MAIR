"""ELF size, linked application check references, and Linux perf counters."""

import re
import subprocess
from collections import defaultdict
from pathlib import Path


CHECK = re.compile(r'''
    (?: __asan_(?: (?:report_)?(?:exp_)?(?:load|store)(?:1|2|4|8|16|_n|N|_periodic)(?:_noabort)?
                 | mem(?:cpy|move|set))
      | __tsan_(?: (?:unaligned_)?(?:volatile_)?(?:read|write|read_write)(?:1|2|4|8|16)
                 | (?:read|write)_(?:range|periodic) | mem(?:cpy|move|set) | vptr_(?:read|update)
                 | atomic(?:8|16|32|64|128)_(?:load|store|exchange|fetch_(?:add|sub|and|or|xor|nand)
                                               |compare_exchange_(?:val|weak|strong))))
    (?:[+-]0x[0-9a-f]+)?
''', re.VERBOSE)
MAP_ROW = re.compile(r'^\s*([\da-f]+)\s+[\da-f]+\s+([\da-f]+)\s+(\d+) (.*)$')
FILE_HEADER = re.compile(r'(.+):\s+file format elf\S+')
SECTION_HEADER = re.compile(r'\s*\d+\s+(\S+)\s+([\da-f]+)\s+[\da-f]+\s+TEXT\s*')
EVENTS = ('instructions', 'branches', 'branch-misses', 'cache-references', 'cache-misses')


def _linked_sections(build, address, size):
    files = defaultdict(dict)
    last_end = None
    with (build / 'target.map').open() as link_map:
        if link_map.readline().split() != 'VMA LMA Size Align Out In Symbol'.split():
            raise ValueError('target.map must be an ELF ld.lld map')
        for line in link_map:
            row = MAP_ROW.fullmatch(line.rstrip('\n'))
            if not row:
                raise ValueError(f'invalid ld.lld map row: {line.rstrip()}')
            vma, length, alignment, entry = row.groups()
            if entry == '.text':
                last_end = int(vma, 16)
                if (last_end, int(length, 16)) != (address, size):
                    raise ValueError('target.map .text does not match the binary')
                continue
            if last_end is None:
                continue
            if not entry.startswith(' '):
                break
            if entry.startswith(' ' * 16):
                continue
            owner, separator, section = entry.strip().rpartition(':(')
            if not separator or not section.endswith(')'):
                raise ValueError(f'unknown ld.lld .text input: {entry}')
            length = int(length, 16)
            alignment = int(alignment)
            start = int(vma, 16)
            if alignment < 1 or start != (last_end + alignment - 1) // alignment * alignment:
                raise ValueError(f'discontinuous .text in target.map: {entry}')
            last_end = start + length
            if not length or owner == '<internal>':
                continue
            archive = re.fullmatch(r'(.+\.a)\((.+)\)', owner)
            path = (build / (archive[1] if archive else owner)).resolve()
            if not path.is_relative_to(build):
                continue
            if path.suffix not in ('.o', '.obj', '.a'):
                raise ValueError(f'expected a native project link input: {owner}')
            object_name = f'{path}({archive[2]})' if archive else str(path)
            key = (object_name, section[:-1])
            if key in files[path]:
                raise ValueError(f'ambiguous input section in target.map: {entry}')
            files[path][key] = length
    if not files or last_end != address + size:
        raise ValueError('incomplete target.map or no linked project .text inputs')
    return files


def _check_refs(objdump, path, wanted):
    seen = set()
    object_name = None
    count_relocations = False
    total = 0
    command = [objdump, '--section-headers', '--reloc', path]
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as process, process.stdout as rows:
        for line in rows:
            line = line.rstrip()
            if not line:
                count_relocations = False
            elif line.startswith((f'{objdump}:', 'llvm-objdump:')):
                raise ValueError(line)
            elif ':\tfile format ' in line:
                header = FILE_HEADER.fullmatch(line)
                object_name = header[1] if header else None
            elif line.startswith('RELOCATION RECORDS FOR ['):
                section = line.removeprefix('RELOCATION RECORDS FOR [').removesuffix(']:')
                count_relocations = (object_name, section) in wanted
            elif count_relocations and not line.startswith('OFFSET'):
                offset, kind, symbol = line.split(maxsplit=2)
                if not kind.startswith('R_') or not re.fullmatch(r'[0-9a-f]+', offset):
                    raise ValueError(f'invalid relocation in {object_name}: {line}')
                total += CHECK.fullmatch(symbol) is not None
            elif line.endswith('TEXT'):
                section = SECTION_HEADER.fullmatch(line)
                if section and (key := (object_name, section[1])) in wanted:
                    if key in seen or int(section[2], 16) != wanted[key]:
                        raise ValueError(f'ambiguous or stale linked section: {key}')
                    seen.add(key)
        if process.wait():
            raise subprocess.CalledProcessError(process.returncode, command)
    if missing := wanted.keys() - seen:
        raise ValueError(f'linked section missing from {path}: {min(missing)}')
    return total


def static_metrics(binary: Path, build_dir: Path, llvm_bin: Path) -> dict:
    """Return ELF file size, .text section size, and linked static check references.

    Link the measured target with ld.lld -Map=target.map. Keep the original
    native objects and archives in build_dir, with external runtimes outside.
    Map paths are absolute or relative to build_dir. An input section counts
    only when it contributes to the final .text. Count each relocation to a
    listed ASan/TSan memory-access callback, including atomic RMW and CAS.
    This measures references, so one check may have several references or none.
    Fence and bookkeeping calls, data references, and DSOs are out of scope.
    The map needs unambiguous section and archive member names. LTO inputs
    and custom linker-script text layouts are outside this metric's contract.
    """
    sizes = subprocess.check_output([llvm_bin / 'llvm-size', '-A', '-d', binary], text=True)
    text = re.findall(r'^\.text\s+(\d+)\s+(\d+)\s*$', sizes, re.MULTILINE)
    if len(text) != 1:
        raise ValueError(f'expected one ELF .text section in {binary}')
    size, address = map(int, text[0])
    inputs = _linked_sections(build_dir.resolve(), address, size)
    refs = sum(
        _check_refs(llvm_bin / 'llvm-objdump', path, sections) for path, sections in inputs.items()
    )
    return dict(binary_bytes=binary.stat().st_size, text_bytes=size, static_check_refs=refs)


def _perf_counts(rows):
    counts = {}
    missing = []
    for row in rows.splitlines():
        if not row.strip() or row.startswith('#'):
            continue
        value, _, event, *_ = row.split(';')
        event = event.partition(':')[0]
        if event not in EVENTS or event in counts:
            raise ValueError(f'unexpected or duplicate perf event: {row}')
        if value in ('<not supported>', '<not counted>'):
            counts[event] = None
            missing.append(f'{event}: {value[1:-1]}')
        else:
            counts[event] = int(value)
    if absent := set(EVENTS) - counts.keys():
        raise ValueError(f'missing perf stat rows: {sorted(absent)}')
    result = {name.replace('-', '_'): count for name, count in counts.items()}
    status = 'ok'
    if missing:
        status = 'unavailable' if len(missing) == len(EVENTS) else 'partial'
    return dict(result, status=status, reason=', '.join(missing) or None)


def perf_metrics(argv, cwd: Path, env: dict, log: Path) -> dict:
    """Run argv once with env in cwd. A nonzero workload exit raises.

    Available events are integer counts. Unavailable events are None, with a
    reason and status of 'partial' or 'unavailable'. All five counters give
    status 'ok'. A separate /bin/true probe identifies perf setup failures.
    Missing perf or denied hardware access still runs and checks the workload.
    log holds its stdout and stderr. When perf runs it, log.stat holds the
    machine-readable counters. Unknown tool errors and invalid stats raise.
    """
    command = ['perf', 'stat', '--no-big-num', '--hybrid-merge', '-x', ';', '-e', ','.join(EVENTS)]
    with log.open('wb') as output:
        try:
            probe = subprocess.run([*command, '--', '/bin/true'], cwd=cwd, env={**env, 'LC_ALL': 'C'},
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        except FileNotFoundError:
            reason = 'perf executable not found'
        else:
            if probe.returncode == 0:
                stats = log.resolve().with_name(log.name + '.stat')
                subprocess.run([*command, '-o', stats, '--', *argv], cwd=cwd, env=env,
                               stdout=output, stderr=subprocess.STDOUT, check=True)
                return _perf_counts(stats.read_text())
            output.write(probe.stdout)
            output.flush()
            reason = probe.stdout.decode(errors='replace').strip()
            if not re.search(r'no permission|permission denied|operation not permitted|not supported|no such device|'
                             r'access to performance monitoring|unable to find PMU|perf not found for kernel', reason, re.I):
                raise subprocess.CalledProcessError(probe.returncode, probe.args, output=probe.stdout)
        subprocess.run(argv, cwd=cwd, env=env, stdout=output, stderr=subprocess.STDOUT, check=True)
    return dict.fromkeys((name.replace('-', '_') for name in EVENTS)) | dict(status='unavailable', reason=reason)
