"""Prepare a signed worker using the existing Release build and owner ABI."""
import argparse
from collections import Counter
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
import contextlib
from dataclasses import dataclass
import gc
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time

import arm_admission

ROOT = Path(__file__).resolve().parents[1]
CODESIGN = '/usr/bin/codesign'


class Failure(Exception):
    pass


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def private(path, *, directory=True):
    info = path.lstat()
    if (info.st_uid != os.getuid() or info.st_mode & 0o077 or
            not (stat.S_ISDIR(info.st_mode) if directory else
                 stat.S_ISREG(info.st_mode) and info.st_nlink == 1)):
        raise Failure('unsafe_static_cache')


def capture(command, cwd, *, data=None):
    # A compiler can outlive a cancelled helper. Keep the project lease
    # until its final audited child has exited.
    lease = os.environ.get('PS5_COLD_LEASE')
    job = arm_admission.current.get()
    descriptors = (int(lease),) if lease else ()
    if job:
        descriptors += (job.stream.fileno(),)
    return subprocess.run(command, cwd=cwd, input=data, stdin=subprocess.DEVNULL if data is None else None,
                          pass_fds=descriptors,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)


def run(command, cwd, reason):
    proc = capture(command, cwd)
    if proc.returncode:
        raise Failure(reason)
    return proc.stdout


def inspect_failure(proc):
    # Mirror preflight's stable error codes. Never forward child diagnostics.
    if proc.returncode != 1 or len(proc.stdout) > 1024:
        return {}
    try:
        report = json.loads(proc.stdout)
    except (ValueError, RecursionError):
        return {}
    if (isinstance(report, dict) and type(report.get('schema_version')) is int and
            report['schema_version'] == 1 and report.get('track') == 'inspect' and
            report.get('status') == 'fail' and report.get('executed') is False and
            report.get('last_stage') in ('none', 'source_opened', 'identified') and
            isinstance(report.get('reason'), str) and re.fullmatch('[a-z_0-9]{1,128}', report['reason'])):
        return {'inspect_reason': report['reason']}
    return {}


def recipe(build):
    # CMake supplies the SDK, CPU ABI, libraries and qualification controls.
    # Link the generated object ahead of the unbound archive member.
    if build.stat().st_uid != os.getuid() or build.stat().st_mode & 0o022:
        raise Failure('unsafe_static_build')
    source = ROOT / 'src/cpu/arm_native.cpp'
    commands = json.loads((build / 'compile_commands.json').read_text())
    owner, = [c for c in commands if Path(c['file']) == source and
              'CMakeFiles/ps5_cpu.dir/' in c['command']]
    compile_args = shlex.split(owner['command'])
    link = shlex.split((build / 'CMakeFiles/ps5_live.dir/link.txt').read_text())
    macro = '-DPS5_ARM_NATIVE_HEADER="' + str(source.with_name('static_unbound.hpp')) + '"'
    if (Path(owner['directory']).resolve() != build or macro not in compile_args
            or link[link.index('-o') + 1] != 'ps5_live' or 'libps5_cpu.a' not in link
            or '-DPS5_ARM_FIXED_PAGES' not in compile_args or '-DPS5_ARM_SERVICE_RESUME' not in compile_args):
        raise Failure('static_build_required')
    return compile_args, link, macro


def fingerprint(build, recipe_args, *, renderer=False):
    compile_args, link, _ = recipe_args
    h = hashlib.sha256(json.dumps(recipe_args).encode())
    # ps5_native_text includes the exact IntegerComparator proof. The
    # generator and CPU headers below cover both sides of the record ABI.
    paths = [ROOT / 'experiments/cpu/entitlements.plist', build / 'ps5_live', build / 'ps5_native_text']
    for pattern in ('arm_*.py', 'native_*.py', 'graph_*.py', 'fex_regions_aot.py'):
        paths.extend(sorted((ROOT / 'tools').glob(pattern)))
    paths.extend(sorted((ROOT / 'src/cpu').glob('*.hpp')))
    paths.append(ROOT / 'src/cpu/arm_native.cpp')
    for path in paths:
        h.update(path.name.encode() + bytes.fromhex(digest(path)))
    for arg in [compile_args[0], link[0], *(a for a in link if a.endswith(('.o', '.a')))]:
        if renderer:
            h.update(bytes.fromhex(digest(build / arg)))
        info = (build / arg).stat()
        h.update(str((arg, info.st_size, info.st_mtime_ns, info.st_ino)).encode())
    h.update(sys.version.encode())
    return h.hexdigest()


def read_seeds(path, *, frames=None):
    """Read RX-relative starts and optionally retain validated unwind extents."""
    with path.open(encoding='ascii') as stream:
        image_format, unwind = next(stream).split()
        seeds = []
        ranges = []
        for line in stream:
            if line == 'overflow\n':
                return (), dict(format=image_format, unwind=unwind, overflow=True)
            offset, source, *extent = line.split()
            start = int(offset)
            seeds.append((start, source))
            # Older snapshots supply starts only. Never infer a function's
            # extent from its neighbors or expose offsets in the report.
            if extent:
                length, = extent
                if unwind != 'unwind-index' or 'unwind' not in source.split('+'):
                    raise ValueError('invalid unwind extent')
                ranges.append((start, start + int(length)))
    if frames is not None:
        frames.extend(ranges)
    return seeds, dict(format=image_format, unwind=unwind, starts=len({p for p, _ in seeds}),
                       sources=Counter(source for _, source in seeds))


@dataclass(frozen=True)
class Library:
    base: int
    entry: int
    sha256: str
    image: Path
    callbacks: Path
    tables: Path
    seeds: Path

    def identity(self):
        return [self.base, self.entry, self.sha256, digest(self.image), digest(self.callbacks),
                digest(self.tables), digest(self.seeds)]


def read_libraries(directory, base, size):
    """Validate the ordered, private extractor output before looking up a worker."""
    from fex_regions_aot import valid_text_range
    private(directory)
    manifest = directory / 'manifest.json'
    private(manifest, directory=False)
    if manifest.stat().st_size > 65536:
        raise Failure('invalid_static_libraries')

    def unique(fields):
        record = dict(fields)
        if len(record) != len(fields):
            raise Failure('invalid_static_libraries')
        return record

    data = json.loads(manifest.read_bytes(), object_pairs_hook=unique)
    if (not isinstance(data, dict) or set(data) != {'version', 'libraries'} or
            type(data['version']) is not int or data['version'] != 1 or
            not isinstance(data['libraries'], list) or len(data['libraries']) > 127 or
            not valid_text_range(base, size)):
        raise Failure('invalid_static_libraries')
    ranges = [(base, base + size)]
    images = []
    for index, row in enumerate(data['libraries'], 1):
        if (not isinstance(row, dict) or set(row) != {'index', 'base', 'entry', 'sha256'} or
                any(type(row[k]) is not int for k in ('index', 'base', 'entry')) or
                row['index'] != index or not isinstance(row['sha256'], str) or
                len(row['sha256']) != 64 or any(c not in '0123456789abcdef' for c in row['sha256'])):
            raise Failure('invalid_static_libraries')
        files = [directory / f'{index}.{ext}' for ext in ('image', 'callbacks', 'tables', 'seeds')]
        for path in files:
            private(path, directory=False)
        start, length = row['base'], files[0].stat().st_size
        if (not valid_text_range(start, length) or not start <= row['entry'] < start + length or
                any(start < b and a < start + length for a, b in ranges)):
            raise Failure('invalid_static_libraries')
        ranges.append((start, start + length))
        images.append(Library(start, row['entry'], row['sha256'], *files))
    return images


# Layout heuristics only. Every lowered site retains a native entry.
MAX_LOOP_COPIES = 4
SUCCESSOR_DEPTH = 16
INSTRUCTIONS_PER_UNIT = 18432
BLOCKS_PER_STRIPE = 128


def compact_heads(blocks, graphs):
    """Return the heads that use existing compiled resume bodies."""
    # A loop can reach many unrelated blocks. Identify cycles with two
    # iterative DFS passes so even a deep guest graph needs no recursion.
    edges = {pc: [v for v in seq[-1][2] if v in blocks] for pc, seq in blocks.items()}
    parents = {pc: [] for pc in blocks}
    for pc, targets in edges.items():
        for dst in targets:
            parents[dst].append(pc)
    seen, order = set(), []
    for pc in blocks:
        if pc in seen:
            continue
        work = [(pc, False)]
        while work:
            node, done = work.pop()
            if done:
                order.append(node)
            elif node not in seen:
                seen.add(node)
                work.append((node, True))
                work.extend((dst, False) for dst in edges[node] if dst not in seen)

    # Traverse the reversed graph in decreasing finish order. A singleton
    # component is cyclic only when it has an edge to itself.
    cycles = []
    for pc in reversed(order):
        if pc not in seen:
            continue
        component = [pc]
        seen.remove(pc)
        for target in component:
            for parent in parents[target]:
                if parent in seen:
                    seen.remove(parent)
                    component.append(parent)
        if len(component) > 1 or pc in edges[pc]:
            shape = tuple(sorted(len(blocks[node]) for node in component))
            cycles.append((shape, component))

    # Preserve distinct loops even when they are large. Bound duplication
    # for recurring block lengths. This is a cost estimate, never evidence
    # of equivalent code. Each site keeps its own PC, span and operands.
    copies = Counter(shape for shape, _ in cycles)
    keep = {node.pc for graph in graphs for node in graph.nodes}
    for shape, component in cycles:
        if copies[shape] <= MAX_LOOP_COPIES:
            keep.update(component)
    # A callee can execute on every iteration even if it never branches
    # back into its caller. Follow direct calls, continuations and local
    # edges in breadth-first order so the bound is the shortest distance
    # from any selected node. Each retained head enters the frontier once.
    frontier = keep
    for _ in range(SUCCESSOR_DEPTH):
        frontier = {dst for pc in frontier for dst in edges[pc]} - keep
        if not frontier:
            break
        keep.update(frontier)
    return blocks.keys() - keep


class ImageUnits:
    """Route complete graph and block definitions to private C++ units."""

    def __init__(self, files, pages=None, library=False, *, span_data=None, entries=None):
        self.files = files
        self.pages = pages
        self.library = library
        self.span_data = span_data
        self.entries = entries

    def start(self, owner, blocks, graphs):
        self.owner = owner
        stage = Path(owner.name).parent
        self.table_directory = stage if self.span_data is not None else None
        self.shared = self.stream = self.files.enter_context((stage / 'shared.hpp').open('x'))
        # Bound simultaneous Clang memory and avoid launching idle compilers
        # for small fixtures. Keep graph wrappers together with their graph.
        self.compact = compact_heads(blocks, graphs)
        ordinary = len(blocks) - len(self.compact)
        work = sum(len(seq) for pc, seq in blocks.items() if pc not in self.compact)
        # Size units by the instructions Clang must specialize. Interleave
        # adjacent groups to spread long runs of expensive blocks.
        count = (work + INSTRUCTIONS_PER_UNIT - 1) // INSTRUCTIONS_PER_UNIT
        count = min(24, max(2, count))
        width = max(1, (ordinary + count - 1) // count)
        self.width = min(BLOCKS_PER_STRIPE, width)
        print('#include "shared.hpp"', file=owner)
        self.parts = [self.image(f'image{index}.hpp') for index in range(count)]
        self.next = self.graph = 0

    def image(self, name):
        path = Path(self.owner.name).with_name(name)
        part = self.files.enter_context(path.open('x'))
        print('#define PS5_ARM_IMAGE_UNIT 1\n#include "shared.hpp"', file=part)
        return part

    def function(self, *, graph=False):
        # Keep adjacent blocks together. Distribute larger graphs separately.
        if graph:
            self.stream = self.parts[self.graph % len(self.parts)]
            self.graph += 1
        else:
            self.stream = self.parts[(self.next // self.width) % len(self.parts)]
            self.next += 1


def static_providers(callbacks, tables, frames):
    """Build one image's discovery providers for both generation and analysis."""
    from functools import partial
    import arm_tables
    from arm_pointers import pointers
    from arm_switches import StrictSwitches
    slots = {}
    for line in callbacks.read_text(encoding='ascii').splitlines():
        address, kind = line.split()
        slot = int(address)
        if not 0 <= slot <= (1 << 64) - 8 or slot in slots:
            raise ValueError('invalid callback slot')
        slots[slot] = kind
    readonly = tuple(arm_tables.ranges(tables.read_bytes()))
    providers = (pointers(slots), partial(arm_tables.targets, readonly=readonly))
    if frames and readonly:
        providers += (StrictSwitches(readonly, frames),)
    return providers


def generate(rx, base, entry, header, stats, callbacks, tables, *, seeds, timings, frames=(),
             pages=None, library=False, span_data=None, entries=None):
    import arm_native
    original = sys.argv
    # The request-local instruction inventory is acyclic. Repeatedly scanning
    # the entire graph for cycles during lowering is expensive on large images.
    collect = gc.isenabled()
    gc.disable()
    try:
        sys.argv = ['arm_native.py', '--static', str(rx), '--base', str(base),
                    '--entry', str(entry), '--output', str(header)]
        if stats:
            sys.argv.append('--dispatch-stats')
        with contextlib.redirect_stdout(sys.stderr):
            if timings and (clock := timings.get('_clock')):
                clock.mark('discovery')
            providers = static_providers(callbacks, tables, frames)
            with contextlib.ExitStack() as files:
                units = ImageUnits(files, pages, library, span_data=span_data, entries=entries)
                arm_native.main(seeds=seeds, providers=providers, units=units, timings=timings)
                return [header, *(Path(out.name) for out in units.parts)]
    except (SystemExit, ValueError) as exc:
        raise Failure('static_generation_failed') from exc
    finally:
        sys.argv = original
        if collect:
            gc.enable()


def prove_comparators(extractor, data, targets, *, audit=None):
    # Frame bytes from the very same snapshot used for lowering. Limit the
    # transient request to 1 MiB even for many distinct comparators.
    widths = {}
    for start in range(0, len(targets), 4096):
        batch = targets[start:start+4096]
        request = bytearray()
        for offset in batch:
            body = data[offset:offset+255]
            request.append(len(body))
            request.extend(body)
        if audit:
            audit.proof_batches += 1
        reply = capture([extractor, '--prove-comparators'], None, data=request)
        if (reply.returncode or len(reply.stdout) != len(batch) or
                any(width not in (0, 2, 4) for width in reply.stdout)):
            raise Failure('invalid_static_proof')
        widths.update(zip(batch, reply.stdout))
    return widths


def entry_table(extractor, audit=None):
    from functools import partial
    import arm_entries
    proof = partial(prove_comparators, extractor, audit=audit) if extractor else None
    return arm_entries.Table(proof)


def generate_images(header, rx, base, entry, stats, seeds, timings, libraries, *,
                    frames=(), extractor=None, audit=None):
    """Stream disjoint inventories one at a time. No image consumes another's decode budget."""
    stage = header.parent
    import arm_entries
    import arm_spans
    entries = entry_table(extractor, audit)
    span_data = arm_spans.Table()

    def finish(headers):
        with header.open('a') as owner:
            print(arm_spans.declaration(span_data.count), file=owner)
            print(arm_entries.declaration(entries.count), file=owner)
            for line in entries.callback_lines():
                print(line, file=owner)
        digests = {'spans.o': span_data.write(stage / 'spans.o'),
                   'entries.o': entries.write(stage / 'entries.o')}
        return headers, span_data.payloads, digests

    if not libraries:
        headers = generate(rx, base, entry, header, stats, stage / 'callbacks', stage / 'tables',
                           seeds=seeds, timings=timings, frames=frames, span_data=span_data, entries=entries)
        return finish(headers)
    pages, headers = [], [header]
    discovery = 0
    with header.open('x') as owner:
        for index, image in enumerate([None, *libraries]):
            directory = stage / str(index)
            directory.mkdir()
            if image:
                rx, base, entry = image.image, image.base, image.entry
                callbacks, tables = image.callbacks, image.tables
                frames = []
                seeds, _ = read_seeds(image.seeds, frames=frames)
            else:
                callbacks, tables = stage / 'callbacks', stage / 'tables'
            parts = generate(rx, base, entry, directory / 'program.hpp', stats, callbacks,
                             tables, seeds=seeds, timings=timings, frames=frames, pages=pages,
                             library=bool(image), span_data=span_data, entries=entries)
            discovery += timings['discovery_ms']
            headers.extend(parts[1:])
            print(f'#include "{index}/program.hpp"', file=owner)
        print('#define PS5_ARM_LIBRARY_IMAGES 1', file=owner)
        print('static constexpr Image library_images[] = {', file=owner)
        for image in libraries:
            print(f'  library_{image.base},', file=owner)
        print('};', file=owner)
    # Every unit must agree on the meaning of a Machine page grant slot.
    import arm_native
    with (stage / 'shared.hpp').open('x') as shared:
        print('#pragma once', file=shared)
        for line in arm_native.page_plan(pages, 'inline'):
            print(line, file=shared)
    timings['discovery_ms'] = discovery
    timings['library_images'] = len(libraries)
    return finish(headers)


def assembly_sources(headers, span_data):
    # A checked-only library contributes its descriptor but no spans.
    # Every nonempty image needs its bytes even without resume handlers.
    directories = list(dict.fromkeys(h.parent for h in headers[1:]))
    expected = []
    for directory in directories:
        declarations = re.findall(rb'^extern "C" const uint8_t ps5_spans_([0-9]+)\[([0-9]+)\];$',
                                  (directory / 'program.hpp').read_bytes(), re.M)
        expected.extend((directory, int(base), int(size)) for base, size in declarations)
    if (not expected or expected[0][0] != directories[0] or
            [(p.directory, p.base, p.size) for p in span_data] != expected or
            len({p.base for p in span_data}) != len(expected)):
        raise Failure('invalid_static_spans')
    return [*(p.source for p in span_data),
            *(h.with_name('resume_data.s') for h in headers if h.name == 'resumes.hpp')]


def resume_link_flags(objects):
    # Keep the pointer-free tables read-only, even across multiple images.
    if any(obj.name == 'resume_data.o' for obj in objects):
        return ['-Wl,-segprot,__PS5_RESUME,r,r']
    return []


def verify_spans(span_data):
    for payload in span_data:
        private(payload.source, directory=False)
        private(payload.binary, directory=False)
        if (payload.source.read_bytes() != payload.assembly().encode() or
                payload.binary.stat().st_size != payload.size or digest(payload.binary) != payload.sha256):
            raise Failure('invalid_static_spans')


def valid(directory, key):
    try:
        private(directory)
        worker, manifest = directory / 'ps5_live', directory / 'manifest.json'
        private(worker, directory=False)
        private(manifest, directory=False)
        if (not os.access(worker, os.X_OK) or manifest.stat().st_size > 512 or
                json.loads(manifest.read_text()) != dict(key=key, sha256=digest(worker))):
            return False
        run([CODESIGN, '--verify', '--strict', worker], directory, 'static_signature_failed')
        return True
    except (OSError, ValueError, Failure):
        return False


def elapsed(start):
    return (time.monotonic_ns() - start) / 1e6


def available_memory():
    """Estimate reclaimable bytes on macOS. Unknown capacity means serial."""
    try:
        report = subprocess.check_output(
            ['/usr/bin/vm_stat'], stderr=subprocess.DEVNULL, timeout=2,
            env={**os.environ, 'LC_ALL': 'C'}, text=True)
        lines = report.splitlines()
        page = int(lines[0].split('page size of ')[1].split()[0])
        pages = {key: int(value.strip().rstrip('.'))
                 for key, _, value in (line.partition(':') for line in lines)
                 if key in ('Pages free', 'Pages inactive')}
        if page in (4096, 16384) and min(pages.values()) >= 0:
            return page * (pages['Pages free'] + pages['Pages inactive'])
    except (OSError, subprocess.SubprocessError, ValueError, IndexError, KeyError):
        pass
    return 0


COMPILER_OVERHEAD = 512 << 20


def compiler_cost(size):
    return COMPILER_OVERHEAD + 32 * size


def next_batch(sizes, cpus, available, pending, active):
    # Reserve half the snapshot for the host. Charge 512 MiB per compiler
    # plus 32x generated text. A unit over budget must still run on its own.
    def weight(i):
        return compiler_cost(sizes[i])

    free = available // 2 - sum(weight(i) for i in active)
    batch = []
    for i in pending:
        if len(batch) + len(active) >= cpus:
            break
        cost = weight(i)
        if cost > free and (active or batch):
            continue
        batch.append(i)
        free -= cost
        if free < COMPILER_OVERHEAD:
            break
    return batch


def header_sizes(headers):
    shared = headers[0].with_name('shared.hpp').stat().st_size
    sizes = [path.stat().st_size + shared for path in headers]
    # The combined owner includes each image's declarations and descriptor.
    directories = {path.parent for path in headers[1:] if path.parent != headers[0].parent}
    for directory in directories:
        sizes[0] += sum((directory / name).stat().st_size
                        for name in ('program.hpp', 'shared.hpp'))
    for i, path in enumerate(headers[1:], 1):
        if path.parent in directories:
            sizes[i] += path.with_name('shared.hpp').stat().st_size
    return sizes


def compile_headers(headers, compile_unit, result):
    sizes = header_sizes(headers)
    cpus = os.cpu_count() or 1
    available = available_memory()
    job = arm_admission.current.get()
    if job:
        job.progress()  # Generation finished.
        # Bound every possible refill, including shared and library headers.
        # Include the generator high-water mark even if some pages were
        # released. Unknown measurements keep the ticket exclusive.
        peak = arm_admission.generation_peak()
        cost = peak + sum(map(compiler_cost, sizes))
        if peak and len(sizes) < cpus and cost < available // 2:
            job.enter(len(sizes), cost, cpus, available // 2)
        else:
            job.enter()
    groups, active = [], {}
    # Only promote a unit if its text alone exceeds one CPU's share of
    # the queue. Sorting every unit by size clusters large allocations.
    # Preserve header order within each group and when all CPUs suffice.
    order = list(range(len(headers)))
    if available and 1 < cpus < len(headers):
        share = sum(sizes) // cpus
        order.sort(key=lambda i: sizes[i] > share, reverse=True)
    pending = dict.fromkeys(order)
    peak = 0
    times = [None] * len(headers)
    with ThreadPoolExecutor(max_workers=cpus, initializer=arm_admission.current.set,
                            initargs=(job,)) as pool:
        # Refill individual slots as soon as the compiler releases its memory.
        while pending or active:
            batch = next_batch(sizes, cpus, available, pending, active.values())
            if batch:
                groups.append(len(batch))
                for i in batch:
                    del pending[i]
                    active[pool.submit(compile_unit, headers[i])] = i
                peak = max(peak, len(active))
            done, _ = wait(active, return_when=FIRST_COMPLETED)
            for future in done:
                times[active.pop(future)] = future.result()
            if job:
                job.progress()
    result.update(compile_cpu_limit=cpus, compile_budget_mib=(available // 2) >> 20,
                  compile_batches=groups, compile_workers=peak)
    return times


def compile_worker(build, args, rx, base, entry, stage, result, *, seeds, frames, libraries, audit=None, renderer=None):
    import arm_spans
    compile_args, link, macro = args
    header, worker = stage / 'program.hpp', stage / 'ps5_live'
    start = time.monotonic_ns()
    headers, span_data, digests = generate_images(
        header, rx, base, entry, '-DPS5_ARM_DISPATCH_STATS' in compile_args, seeds, result, libraries,
        frames=frames, extractor=build / 'ps5_native_text', audit=audit)
    assembly = assembly_sources(headers, span_data)
    if audit:
        audit.clock.mark('executable')
        audit.generated(headers, assembly)
    result['emit_ms'] = elapsed(start)
    # Keep the original wall total. Generation includes setup and file closure.
    result['generation_ms'] = result['emit_ms'] - result['discovery_ms']
    start = time.monotonic_ns()
    def compile_source(command, cwd):
        if audit:
            audit.compile(command, cwd)
        else:
            run(command, cwd, 'static_compile_failed')

    def compile_unit(path):
        command = compile_args.copy()
        command[command.index(macro)] = f'-DPS5_ARM_NATIVE_HEADER="{path}"'
        command[command.index('-o') + 1] = str(path.with_suffix('.o'))
        begin = time.monotonic_ns()
        compile_source(command, build)
        return elapsed(begin)

    owner, *times = compile_headers(headers, compile_unit, result)
    objects = [path.with_suffix('.o') for path in headers]
    if audit:
        audit.clock.mark('data')
    # Assemble serially after the C++ jobs release their memory. Resolve
    # .incbin relative to each private image directory, including libraries.
    verify_spans(span_data)
    for path in assembly:
        obj = path.with_suffix('.o')
        command = compile_args.copy()
        command[command.index(macro)] = '-Qunused-arguments'
        command[command.index(str(ROOT / 'src/cpu/arm_native.cpp'))] = path.name
        command[command.index('-o') + 1] = str(obj)
        compile_source(command, path.parent)
        arm_admission.current.get().progress()
        objects.append(obj)
    for name in ('spans.o', 'entries.o'):
        obj = stage / name
        private(obj, directory=False)
        if digest(obj) != digests[name]:
            raise Failure('invalid_static_' + obj.stem)
    # Keep the descriptor fixups next to their former owner, ahead of
    # potentially large pointer-free payloads. Preserve all other link order.
    objects.insert(1, stage / 'spans.o')
    objects.append(stage / 'entries.o')
    private(objects[0], directory=False)
    try:
        if not arm_spans.verify_layout(objects[0]):
            raise Failure('unsupported_static_span_layout')
    except (struct.error, ValueError) as exc:
        raise Failure('unsupported_static_span_layout') from exc
    images = [t for t, path in zip(times, headers[1:]) if path.name != 'resumes.hpp']
    resumes = [t for t, path in zip(times, headers[1:]) if path.name == 'resumes.hpp']
    result.update(owner_ms=owner, slowest_resume_ms=max(resumes, default=0),
                  image_units=len(images), slowest_image_ms=max(images))
    result['compile_ms'] = elapsed(start)
    start = time.monotonic_ns()
    if audit:
        audit.clock.mark('publish')
    link = link.copy()
    link[link.index('-o') + 1] = str(worker)
    index = link.index('-o')
    link[index:index] = [*map(str, objects), *resume_link_flags(objects)]
    if renderer:
        # A fixed-size, read-only linker section. Include the ordered generated
        # objects in addition to the cache inputs, before signing the image.
        proof = stage / 'renderer'
        program = hashlib.sha256(b''.join(bytes.fromhex(digest(obj)) for obj in objects))
        proof.write_bytes(renderer + program.digest())
        link.extend(['-Xlinker', '-sectcreate', '-Xlinker', '__TEXT', '-Xlinker',
                     '__ps5_renderer', '-Xlinker', str(proof)])
    if audit:
        audit.link(link, build)
    else:
        run(link, build, 'static_link_failed')
    result['link_ms'] = elapsed(start)
    arm_admission.current.get().progress()
    start = time.monotonic_ns()
    worker.chmod(0o700)
    if audit:
        audit.before_sign(worker)
    run([CODESIGN, '--force', '--sign', '-', '--options', 'runtime', '--entitlements',
         ROOT / 'experiments/cpu/entitlements.plist', worker], build, 'static_sign_failed')
    run([CODESIGN, '--verify', '--strict', worker], build, 'static_signature_failed')
    if audit:
        audit.signed = digest(worker)
    result['sign_ms'] = elapsed(start)
    return worker


# https://github.com/coma8765/gta5-port-macos/blob/master/docs/architecture/STATIC_COMPILATION_ARCHITECTURE.md#worker-cache
def prepare(build, source, result, *, audit=None, display_label=None):
    args = recipe(build)
    directory = build / '.arm-static'
    directory.mkdir(mode=0o700, exist_ok=True)
    private(directory)
    with tempfile.TemporaryDirectory(dir=directory) as temp:
        stage = Path(temp)
        rx = stage / 'image'
        start = time.monotonic_ns()
        callbacks, tables = stage / 'callbacks', stage / 'tables'
        metadata = stage / 'seeds'
        coords = run([build / 'ps5_native_text', source, rx, '--callbacks', callbacks,
                      '--tables', tables, '--seeds', metadata, '--libraries', stage / 'libraries'],
                     build, 'static_image_failed')
        base, entry = map(int, coords.split())
        libraries = read_libraries(stage / 'libraries', base, rx.stat().st_size)
        frames = []
        seeds, result['metadata'] = read_seeds(metadata, frames=frames)
        if audit:
            audit.extracted(stage, args)
        result['extract_ms'] = elapsed(start)
        start = time.monotonic_ns()
        identity = fingerprint(build, args, renderer=bool(display_label))
        if audit and identity != os.environ.pop('PS5_COLD_IDENTITY'):
            raise Failure('static_build_changed')
        inputs = [identity, base, entry, digest(rx), digest(callbacks), digest(tables), digest(metadata)]
        if libraries:
            inputs.append([image.identity() for image in libraries])
        key = hashlib.sha256(json.dumps(inputs).encode()).hexdigest()
        # Match the full build and extracted input identity before any
        # display-only key suffix. Never expose the cache key in a filename.
        match = None if audit else hashlib.sha256(key.encode()).digest()
        renderer = None
        if display_label:
            renderer = b'PS5R0001' + bytes.fromhex(key) + display_label.encode('ascii')
            key = hashlib.sha256(renderer).hexdigest()
        result['identity_ms'] = elapsed(start)
        slot = directory / key
        with arm_admission.lock_file(directory / (key + '.lock'), private, create=True) as lock:
            start = time.monotonic_ns()
            arm_admission.acquire(lock, time.monotonic() + arm_admission.WAIT_SECONDS)
            result['key_wait_ms'] = elapsed(start)
            result['admission_ms'] = 0
            start = time.monotonic_ns()
            result['cache_hit'] = valid(slot, key)
            result['verify_ms'] = elapsed(start)
            if audit and result['cache_hit'] != (audit.phase == 'warm'):
                raise Failure('unexpected_cache_state')
            if not result['cache_hit']:
                with arm_admission.reserve(private, result, match=match, capacity=available_memory,
                                           publication=lock):
                    worker = compile_worker(build, args, rx, base, entry, stage, result,
                                            seeds=seeds, frames=frames, libraries=libraries,
                                            audit=audit, renderer=renderer)
                if fingerprint(build, recipe(build), renderer=bool(display_label)) != identity:
                    raise Failure('static_build_changed')
                publish = stage / 'publish'
                publish.mkdir(mode=0o700)
                (publish / 'manifest.json').write_text(json.dumps(dict(key=key, sha256=digest(worker))))
                worker.rename(publish / 'ps5_live')
                if slot.is_symlink() or slot.is_file():
                    slot.unlink()
                elif slot.exists():
                    shutil.rmtree(slot)
                publish.rename(slot)
            elif audit:
                audit.warm_hit()
            return slot / 'ps5_live'


def main():
    start = time.monotonic_ns()
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--build-dir', type=Path, required=True)
    mode = cli.add_mutually_exclusive_group(required=True)
    mode.add_argument('--source', type=Path)
    mode.add_argument('--standby', action='store_true', help='preload once and await a picker request')
    cli.add_argument('--launch', nargs=argparse.REMAINDER,
                     help='exec the selected worker with these live arguments (default --auto)')
    cli.add_argument('--display-label', choices=('Scanout', 'Present'),
                     help='build a checkpoint-comparable worker with this Metal command buffer label')
    cli.add_argument('--audit', choices=('cold', 'warm'), help='private path-only benchmark receipt')
    opts = cli.parse_args()
    if opts.display_label and (opts.audit or opts.standby):
        cli.error('--display-label requires ordinary source preparation')
    if opts.audit and (opts.standby or opts.launch is not None):
        cli.error('--audit requires path-only preparation')
    detail = {}
    if opts.standby and opts.launch is not None:
        cli.error('--launch requires --source')
    os.umask(0o077)
    if not opts.audit:
        os.environ.pop('PS5_COLD_LEASE', None)
    os.environ.pop('PS5_FEX_CHECKED_PLAN', None)
    os.environ.pop('PS5_EXPERIMENT_ARM_COLD', None)
    os.environ['PS5_EXPERIMENT_ARM_STATIC'] = '1'
    timing = os.getenv('PS5_ARM_LAUNCH_TIMING') == '1'
    os.environ.pop('PS5_ARM_EXEC_NS', None)
    os.environ.pop('PS5_ARM_SELECTION_NS', None)
    spawn = os.environ.pop('PS5_ARM_SPAWN_NS', '')
    result = dict(cache_hit=False, emit_ms=0, discovery_ms=0, generation_ms=0,
                  compile_ms=0, link_ms=0, sign_ms=0)
    try:
        spawned = int(spawn) if timing and spawn.isdecimal() and len(spawn) <= 20 else 0
        if not 0 < spawned <= start:
            spawned = 0
        # A CLI launcher can stamp selection immediately before spawning us.
        selection = spawned or start
        if opts.standby:
            # This process receives a single selection, then execs the signed
            # worker so the app's stop signal and stdout still follow its PID.
            import arm_native, arm_static, native_graph, native_graph_emit, native_warm
            import graph_offsets, graph_scalar, graph_state
            ready = time.monotonic_ns()
            result['preload_ms'] = (ready - start) / 1e6
            data = sys.stdin.buffer.read(32769)
            if not data:
                return 0
            start = time.monotonic_ns()
            request = json.loads(data)
            source, selected = request['source'], request['selected']
            if (not isinstance(source, str) or not Path(source).is_absolute()
                    or not isinstance(selected, str) or len(selected) != 64
                    or any(c not in '0123456789abcdef' for c in selected)):
                raise Failure('invalid_selection')
            os.environ['PS5_SELECTED_EXECUTABLE_SHA256'] = selected
            opts.source = Path(source)
            if timing:
                selection, launch = request.get('selection_ns'), request.get('launch_ns')
                if not (type(selection) is int and type(launch) is int and 0 < selection <= launch <= start):
                    raise Failure('invalid_selection')
                standby = dict(
                    spawn_to_ready_ms=(ready - spawned) / 1e6 if spawned else None,
                    selection_to_launch_ms=(launch - selection) / 1e6,
                    selection_during_preload=selection < ready,
                    selection_to_ready_wait_ms=max(0, ready - selection) / 1e6,
                    launch_to_ready_wait_ms=max(0, ready - launch) / 1e6,
                    launch_to_request_ms=(start - launch) / 1e6)
                print('ARM_LAUNCH', json.dumps(standby), file=sys.stderr, flush=True)
        elif timing:
            result['spawn_to_main_ms'] = (start - spawned) / 1e6 if spawned else None
        source = opts.source.absolute()
        build = opts.build_dir.resolve(strict=True)
        if opts.launch is not None and not os.getenv('PS5_SELECTED_EXECUTABLE_SHA256'):
            inspected = capture([build / 'ps5run', 'inspect', source, '--json'], build)
            if inspected.returncode:
                detail = inspect_failure(inspected)
                raise Failure('static_inspect_failed')
            os.environ['PS5_SELECTED_EXECUTABLE_SHA256'] = json.loads(inspected.stdout)['executable_sha256']
        audit = None
        if opts.audit:
            from cold_audit import Audit
            audit = Audit(build, opts.audit)
            result['_clock'] = audit.clock
        worker = prepare(build, source, result, audit=audit, display_label=opts.display_label)
        if audit:
            del result['_clock']
            audit.finish(worker)
        prepared = time.monotonic_ns()
        result['total_ms'] = (prepared - start) / 1e6
        if timing:
            result['selection_to_prepared_ms'] = (prepared - selection) / 1e6
        print('ARM_PREBUILD', json.dumps(result, sort_keys=True), file=sys.stderr, flush=True)
        if timing and (opts.standby or opts.launch is not None):
            os.environ['PS5_ARM_SELECTION_NS'] = str(selection)
            os.environ['PS5_ARM_EXEC_NS'] = str(time.monotonic_ns())
        if opts.standby:
            os.execv(worker, [str(worker), '--window', str(source), '--auto'])
        if opts.launch is not None:
            os.execv(worker, [str(worker), str(source), *(opts.launch or ['--auto'])])
        print(worker)
        return 0
    except arm_admission.AdmissionTimeout:
        reason = 'static_admission_timeout'
    except KeyboardInterrupt:
        reason = 'cancelled'
    except Failure as exc:
        reason = str(exc)
    except (OSError, ValueError, KeyError, TypeError, ImportError, RuntimeError):
        reason = 'static_preparation_failed'
    print(json.dumps(dict(status='fail', reason=reason, executed=False, **detail)),
          file=sys.stdout if opts.standby else sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main())
