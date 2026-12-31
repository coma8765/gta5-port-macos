"""Freeze a private static ARM64 control or compare two offline captures.

Only this diagnostic adapter needs the current compiler. Other producers
can write the same ordered streams without reading a control.
"""
import argparse
from collections import Counter
import gc
import gzip
import hashlib
from itertools import zip_longest
import json
import mmap
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

import arm_prebuild as pre
from ssh_bench import host_lock


STREAMS = ('decode', 'variants', 'resumes')
PINS = {
    'pathless': dict(decoded=23225320, lowered=23168942, heads=4744917, continuations=3200985,
                     spans=410649, sites=22971244, checked=56378, ud2=52549, int3=3803, cpuid=15, int=11,
                     bodies=71153),
    'animal-well': dict(decoded=509855, lowered=508085, heads=79219, continuations=52244,
                        spans=7208, sites=502999, checked=1770, ud2=1769, cpuid=1, bodies=2295),
}


class Difference(ValueError):
    """Only public stage names and ordinals may appear in diagnostics."""


def check(ok, message):
    if not ok:
        raise Difference(message)


def validate(stats, control=None):
    for name in ('capped', 'skipped', 'invalid', 'unsupported'):
        check(stats[name] == 0, 'nonzero ' + name)
    check(stats['decoded'] == stats['lowered'] + stats['checked'], 'unaccounted instructions')
    for name, expected in PINS.get(control, {}).items():
        check(stats.get(name) == expected, 'control changed at ' + name)


def decode(rows, instructions, blocks, spans, stats):
    """Join discovery publications to lowered starts without losing checked gaps."""
    import arm_native

    lowered = ((head, blocks[head], j, site) for head in sorted(blocks)
               for j, site in enumerate(blocks[head]))
    current = next(lowered, None)
    span = iter(sorted(spans, key=lambda pair: pair[0]))
    end = 0
    exits = Counter()
    for row in sorted(rows, key=lambda r: r['pc']):
        pc = row['pc']
        limit = pc + len(row['hex']) // 2
        origin = (limit, sorted(row['sources']))
        while pc < limit:
            i = instructions.pop(pc)
            facts = (pc, i.bytes.hex(), i.mnemonic, i.operands, i.addr_size, i.access, origin)
            if current and current[3][0].address == pc:
                head, seq, index, (insn, body, edges, cc) = current
                check(insn == i, 'lowered instruction changed')
                extent = None
                if pc >= end:
                    base, data = next(span)
                    end = base + len(data)
                    check(base == pc, 'span boundary changed')
                    extent = len(data)
                check(data[pc-base:pc-base+i.size] == i.bytes, 'span bytes changed')
                # Native entries exist at every exact start including interior cuts.
                # Body text has no outer generated function or table symbols.
                yield (*facts, 'native', head, index, len(seq), extent, edges, cc, body)
                current = next(lowered, None)
            else:
                check(i.mnemonic in arm_native.CHECKED_EXITS and pc >= end, 'unexpected checked exit')
                exits[i.mnemonic] += 1
                yield (*facts, 'checked', i.mnemonic)
            origin = None
            pc += i.size
        check(pc == limit, 'publication boundary changed')
    check(not instructions and current is None and next(span, None) is None, 'incomplete coverage')
    check(all(stats.get(k, 0) == exits[k] for k in arm_native.CHECKED_EXITS), 'checked kinds changed')
    stats.update(checked=sum(exits.values()))


def write_stream(directory, name, records):
    """One canonical JSON array per line. Compression is not part of identity."""
    encode = json.JSONEncoder(separators=(',', ':'), allow_nan=False).encode
    h = hashlib.sha256()
    previous = ()
    count = 0
    with gzip.open(directory / (name + '.gz'), 'xb', compresslevel=1) as out:
        for row in records:
            key = (row[0], row[1]) if name == 'variants' else (row[0],)
            check(previous < key, 'duplicate or unordered ' + name)
            data = (encode(row) + '\n').encode()
            h.update(data)
            out.write(data)
            previous = key
            count += 1
    return dict(rows=count, sha256=h.hexdigest())


def snapshot(image, directory, *, main, retained=None, extractor=None):
    import arm_native as arm
    import arm_static
    import native_graph
    import native_graph_emit
    from arm_resume import Resumes
    from native_warm import StartupText
    import reference_graph
    import reference_resume

    directory.mkdir(mode=0o700)
    text = StartupText(str(image.base), image.image)
    frames, stats, instructions = [], {}, {}
    seeds, metadata = pre.read_seeds(image.seeds, frames=frames)
    check(not metadata.get('overflow'), 'seed overflow')
    providers = pre.static_providers(image.callbacks, image.tables, frames)
    rows = arm_static.discover(text.data, text.base, image.entry, seeds=seeds, providers=providers,
                               stats=stats, instructions=instructions)
    del providers, frames, seeds
    print('discovery complete', file=sys.stderr, flush=True)
    blocks, spans, observed = arm.inventory(rows, len(rows), image=text, allow_empty=not main,
                                           stats=stats, instructions=instructions)
    del observed
    streams = {'decode': write_stream(directory, 'decode', decode(rows, instructions, blocks, spans, stats))}
    if retained:
        entries = pre.entry_table(extractor)
        entries.collect_callbacks(image.base, text.data, rows)
    del rows, instructions
    stats.update(heads=len(blocks), spans=len(spans))
    check(streams['decode']['rows'] == stats['decoded'], 'incomplete decode')
    validate(stats)
    print('decode recorded', file=sys.stderr, flush=True)
    shortcuts = arm.continuations(blocks)
    graphs = native_graph.select_static(blocks, spans, shortcuts, image.entry)
    check(graphs or not main, 'missing main graph')
    starts = [pc for pc, _ in spans]
    for graph in graphs:
        native_graph.validate(graph, blocks, spans, starts, shortcuts)
    compact = pre.compact_heads(blocks, graphs)
    pages = native_graph_emit.fixed_pages(graphs, blocks, {})
    pages = native_graph_emit.ordinary_pages(pages, graphs, blocks, {})
    if retained:
        if entries.callbacks:
            entries.add(image.base, len(text.data), blocks, compact)
        check_owner(retained, image.base, blocks, spans, compact, entries)
    print('graph planned', file=sys.stderr, flush=True)
    variants = reference_graph.records(blocks, graphs, shortcuts, pages, compact)
    streams['variants'] = write_stream(directory, 'variants', variants)
    print('variants recorded', file=sys.stderr, flush=True)
    predicted = {p for targets in shortcuts.values() if len(targets) > 4 for p in targets}
    plan = Resumes(blocks, shortcuts, pages, predicted, False, arm.lower, arm.verified_ret, compact)
    records = reference_resume.records(plan, stats, directory=retained, image_base=image.base)
    streams['resumes'] = write_stream(directory, 'resumes', records)
    check(streams['resumes']['rows'] == stats['sites'], 'incomplete resume inventory')
    return dict(inputs=image.identity(), stats=stats, pages=pages, streams=streams)


def check_entries(path, base, blocks, compact):
    """Resolve each retained unsigned relocation independently of the writer."""
    import arm_object
    count = sum(map(len, blocks.values()))
    check(path.stat().st_size >= 312, 'retained entries differ')
    with path.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as obj:
        def require(condition):
            check(condition, 'retained entries differ')

        # Single section in the first segment, followed by build version
        # and symbol commands. Check bounds before following any offsets.
        data, alignment, relocs, rows = struct.unpack_from('<4I', obj, 32 + 72 + 48)
        symbols, total, strings, length = struct.unpack_from('<4I', obj, 32 + 152 + 24 + 8)
        require(data == 312 and alignment == 3 and rows == count and relocs == data + 16 * count)
        require(symbols == relocs + 8 * count and strings == symbols + 16 * total and
                strings + length == len(obj) and total > 1)
        require(obj[:data] == arm_object.prefix(count, 16, total, length))
        require(obj[strings:strings+14] == b'\0_ps5_entries\0')
        require(struct.unpack_from('<IBBHQ', obj, symbols) == (1, 0x1f, 1, 0, 0))
        index = 0
        for head, seq in blocks.items():
            for insn, *_ in seq:
                pc, addend = struct.unpack_from('<QQ', obj, data + 16 * index)
                offset, flags = struct.unpack_from('<II', obj, relocs + 8 * (count - index - 1))
                ordinal = flags & 0xffffff
                require(pc == insn.address and addend == 0 and offset == 16 * index + 8)
                require(flags >> 24 == 0x0e and 0 < ordinal < total)
                name, kind, section, desc, value = struct.unpack_from('<IBBHQ', obj, symbols + 16 * ordinal)
                require((kind, section, desc, value) == (1, 0, 0, 0))
                target = f'b{head}' if pc == head and head not in compact else f'r{base}'
                expected = f'__ZN3ps53cpu10arm_native{len(target)}{target}ERNS1_7MachineE\0'.encode()
                require(obj[strings+name:strings+name+len(expected)] == expected)
                index += 1


def check_spans(path, symbol, spans):
    """Check the retained single-image rows against discovery, including every addend."""
    import arm_object

    def require(condition):
        check(condition, 'retained span descriptors differ')

    count = len(spans)
    names = b'\0_ps5_spans\0_' + symbol.encode('ascii') + b'\0'
    names += bytes(-len(names) % 8)
    header = arm_object.prefix(count, 24, 2, len(names))
    reloc = len(header) + 24 * count
    symbols = reloc + 8 * count
    require(path.stat().st_size == symbols + 32 + len(names))
    with path.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as obj:
        require(obj[:len(header)] == header and obj[symbols+32:] == names)
        require(struct.unpack_from('<IBBHQ', obj, symbols) == (1, 0x1f, 1, 0, 0))
        require(struct.unpack_from('<IBBHQ', obj, symbols + 16) == (12, 1, 0, 0, 0))
        offset = 0
        for i, (pc, data) in enumerate(spans):
            require(struct.unpack_from('<3Q', obj, len(header) + 24*i) == (pc, offset, len(data)))
            require(struct.unpack_from('<II', obj, reloc + 8*(count-i-1)) == (24*i + 8, 0x0e000001))
            offset += len(data)


def check_owner(root, base, blocks, spans, compact, entries):
    """Optional exact pin of an existing single-image control before comparing layouts."""
    import arm_entries
    import arm_spans

    with (root / 'program.hpp').open('r') as owner:
        def expect(line):
            check(owner.readline() == line + '\n', 'retained owner differs')
        expect('#include "shared.hpp"')
        symbol = f'ps5_spans_{base}'
        size = sum(len(data) for _, data in spans)
        expect(f'extern "C" const uint8_t {symbol}[{size}];')
        check((root / 'span_data.s').read_text() ==
              f'.section __DATA_CONST,__const\n.private_extern _{symbol}\n_{symbol}:\n.incbin "spans.bin"\n',
              'retained span assembly differs')
        check_spans(root / 'spans.o', symbol, spans)
        with (root / 'spans.bin').open('rb') as payload:
            for _, data in spans:
                check(payload.read(len(data)) == data, 'retained span bytes differ')
            check(not payload.read(1), 'extra retained span bytes')
        for line in arm_spans.declaration(len(spans)).splitlines():
            expect(line)
        for line in arm_entries.declaration(sum(map(len, blocks.values()))).splitlines():
            expect(line)
        for line in entries.callback_lines():
            expect(line)
        check(not owner.read(1), 'unexpected retained tables')
    check_entries(root / 'entries.o', base, blocks, compact)
    with (root / 'shared.hpp').open() as shared:
        aliases = (line for line in shared if line.startswith('inline constexpr Block '))
        for pc in sorted(compact):
            check(next(aliases, None) == f'inline constexpr Block b{pc} = r{base};\n',
                  'retained compact binding differs')
        check(next(aliases, None) is None, 'extra retained compact binding')


def extract(build, source, stage):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}

    def run(command):
        return subprocess.check_output(command, env=env, stderr=subprocess.DEVNULL)
    report = json.loads(run([build / 'ps5run', 'inspect', source, '--json']))
    selected = report['executable_sha256']
    check(report['status'] == 'pass' and report['track'] == 'inspect' and report['executed'] is False
          and re.fullmatch('[a-f0-9]{64}', selected), 'invalid executable inspection')
    env['PS5_SELECTED_EXECUTABLE_SHA256'] = selected
    files = [stage / name for name in ('image', 'callbacks', 'tables', 'seeds')]
    coords = run([build / 'ps5_native_text', source, files[0], '--callbacks', files[1],
                  '--tables', files[2], '--seeds', files[3], '--libraries', stage / 'libraries'])
    base, entry = map(int, coords.split())
    libraries = pre.read_libraries(stage / 'libraries', base, files[0].stat().st_size)
    return [pre.Library(base, entry, selected, *files), *libraries], report['descriptor']['version']


def retained_inputs(root):
    for path in sorted(root.iterdir()):
        if path.suffix in ('.bin', '.hpp', '.s') or path.name in ('spans.o', 'entries.o'):
            yield path
        if re.fullmatch(r'image[0-9]+[.]hpp', path.name):
            # Older units include shared.hpp directly. Only pin a scoped
            # include when the corresponding unit actually uses it.
            include = path.with_suffix('.inc')
            with path.open('rb') as unit:
                unit.readline()  # PS5_ARM_IMAGE_UNIT
                scoped = unit.readline().strip() == f'#include "{include.name}"'.encode()
            if scoped:
                yield include


def capture(args):
    import capstone

    root = args.output.resolve()
    check(not any(root.is_relative_to(path) for path in
                  (pre.ROOT, Path(__file__).resolve().parents[1], args.source.resolve(), args.build_dir.resolve())),
          'choose a private directory outside the build and source trees')
    revision = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=pre.ROOT, text=True).strip()
    # Pin local research edits as well as the upstream commit.
    compiler = {path.name: pre.digest(path)
                for pattern in ('arm_*.py', 'native_*.py', 'graph_*.py', 'fex_regions_aot.py')
                for path in sorted((pre.ROOT / 'tools').glob(pattern))}
    manifest = dict(schema=1, revision=revision, compiler=compiler, capstone=capstone.__version__, images=[],
                    extractor=pre.digest(args.build_dir / 'ps5_native_text'))
    with host_lock(shared=True, wait=args.wait), tempfile.TemporaryDirectory() as scratch:
        images, version = extract(args.build_dir, args.source, Path(scratch))
        manifest.update(version=version)
        check(not args.retained or len(images) == 1, 'retained pin requires one image')
        root.mkdir(mode=0o700)
        for index, image in enumerate(images):
            result = snapshot(image, root / str(index), main=index == 0, retained=args.retained,
                              extractor=args.build_dir / 'ps5_native_text')
            manifest['images'].append(result)
        if args.retained:
            manifest['retained'] = {p.name: pre.digest(p) for p in retained_inputs(args.retained)}
    with (root / 'manifest.json').open('x') as out:
        json.dump(manifest, out, indent=2)
    return summary(manifest)


def summary(manifest):
    return dict(images=len(manifest['images']), counts=[im['stats'] for im in manifest['images']])


def read(root):
    pre.private(root)
    doc = json.loads((root / 'manifest.json').read_bytes())
    check(doc['schema'] == 1 and doc['images'] and re.fullmatch('[a-f0-9]{40}(?:[a-f0-9]{24})?', doc['revision']),
          'invalid capture')
    compiler = doc['compiler']
    check(isinstance(doc['capstone'], str) and doc['capstone'] and
          {'arm_prebuild.py', 'arm_native.py', 'arm_resume.py'} <= compiler.keys() and
          all(re.fullmatch('[a-f0-9]{64}', h) for h in (doc['extractor'], *compiler.values())),
          'invalid compiler provenance')
    for image in doc['images']:
        stats, streams = image['stats'], image['streams']
        base, entry, *digests = image['inputs']
        check(type(base) is int and type(entry) is int and len(digests) == 5 and
              all(re.fullmatch('[a-f0-9]{64}', h) for h in digests), 'invalid image provenance')
        check(all(type(n) is int and n >= 0 for n in stats.values()) and
              set(streams) == set(STREAMS) and streams['decode']['rows'] == stats['decoded'] and
              streams['resumes']['rows'] == stats['sites'] and streams['variants']['rows'] >= stats['heads']
              and stats['sites'] >= stats['bodies'], 'inconsistent record counts')
    return doc


def compare_stream(left, right, name, a, b, image):
    digest = hashlib.sha256()
    count = 0
    with gzip.open(left / (name + '.gz'), 'rb') as control, gzip.open(right / (name + '.gz'), 'rb') as other:
        for count, (first, second) in enumerate(zip_longest(control, other), 1):
            if first != second:
                raise Difference(f'image {image}, {name} record {count} differs')
            digest.update(first)
    check(a == b == dict(rows=count, sha256=digest.hexdigest()), 'corrupt ' + name)


def compare(args):
    reference, candidate = read(args.reference), read(args.candidate)
    check(reference['version'] == candidate['version'], 'input version changed')
    if args.control:
        version = {'pathless': '02.000.000', 'animal-well': '01.000.011'}[args.control]
        check(reference['version'] == version, 'unexpected control version')
    for index, (a, b) in enumerate(zip_longest(reference['images'], candidate['images'])):
        check(a and b and a['inputs'] == b['inputs'], 'image input changed')
        validate(a['stats'], args.control if not index else None)
        for name in STREAMS:
            compare_stream(args.reference / str(index), args.candidate / str(index), name,
                           a['streams'][name], b['streams'][name], index)
        validate(b['stats'])
        check(a['stats'] == b['stats'] and a['pages'] == b['pages'], 'image totals or page grants changed')
    return dict(status='match', **summary(candidate))


def main():
    os.umask(0o077)
    cli = argparse.ArgumentParser(description=__doc__)
    modes = cli.add_subparsers(required=True)
    record = modes.add_parser('capture')
    record.set_defaults(action=capture)
    for key in ('source', 'build-dir', 'output'):
        record.add_argument('--' + key, type=Path, required=True)
    record.add_argument('--retained', type=Path, help='cross-check retained single-image control tables')
    record.add_argument('--wait', type=float, default=0, help='maximum lock wait in seconds')
    verify = modes.add_parser('compare')
    verify.set_defaults(action=compare)
    verify.add_argument('reference', type=Path)
    verify.add_argument('candidate', type=Path)
    verify.add_argument('--control', choices=PINS)
    args = cli.parse_args()
    gc.disable()  # As in generation, the per-image inventory is large and acyclic.
    try:
        print(json.dumps(args.action(args), sort_keys=True))
    except (ValueError, KeyError, IndexError, TypeError, AttributeError, OSError, EOFError, RuntimeError,
            pre.Failure, subprocess.SubprocessError) as error:
        reason = str(error) if isinstance(error, Difference) else 'incomplete or invalid capture'
        cli.exit(1, reason + '\n')


if __name__ == '__main__':
    main()
