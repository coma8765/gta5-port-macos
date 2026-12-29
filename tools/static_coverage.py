"""Compare a frozen, private reference window against static ARM coverage offline."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import struct


STAGES = ('discovered', 'lowered', 'emitted', 'runtime_reachable')


def require(ok):
    if not ok:
        raise ValueError('invalid coverage input')


def positive(value):
    return type(value) is int and 0 < value < 1 << 64


def identity(record):
    require(isinstance(record, dict))
    digest, base, size = (record.get(key) for key in ('sha256', 'base', 'size'))
    require(isinstance(digest, str) and re.fullmatch('[0-9a-f]{64}', digest))
    require(positive(base) and positive(size) and base + size <= 1 << 64)
    return digest, size


def stage_offsets(inventory):
    base, size = inventory['base'], inventory['size']
    result = {}
    for stage in STAGES:
        if stage == 'runtime_reachable' and stage not in inventory:
            result[stage] = None
            break
        sites = inventory.get(stage)
        require(isinstance(sites, list) and
                all(type(pc) is int and base <= pc < base + size for pc in sites))
        offsets = {pc - base for pc in sites}
        if result:
            require(offsets <= previous)
        result[stage] = previous = offsets
    return result


def measure(rows, base, size, stages):
    require(isinstance(rows, list))
    counts = Counter()
    excluded = 0
    for row in rows:
        require(isinstance(row, list) and len(row) == 2)
        pc, count = row
        require(type(pc) is int and 0 <= pc < 1 << 64 and positive(count))
        if base <= pc < base + size:
            counts[pc - base] += count
        else:
            excluded += count
    require(counts)
    weight = sum(counts.values())
    hot = {}
    hot_weight = 0
    # Resolve equal counts by image offset, independent of input order and relocation.
    for offset in sorted(counts, key=lambda x: (-counts[x], x)):
        hot[offset] = counts[offset]
        hot_weight += counts[offset]
        if 100 * hot_weight >= 99 * weight:
            break

    coverage, missing = {}, {}
    previous = hot_weight
    for stage, sites in stages.items():
        if sites is None:
            coverage[stage] = None
            if previous:
                missing['unknown'] = previous
            break
        covered = hot.keys() & sites
        total = sum(hot[offset] for offset in covered)
        coverage[stage] = dict(covered_sites=len(covered), covered_weight=total,
                               percent=100 * total / hot_weight)
        if total < previous:
            missing[stage] = previous - total
        previous = total
    return dict(weight=weight, excluded_weight=excluded, hot_sites=len(hot),
                hot_weight=hot_weight, stages=coverage,
                missing=dict(sorted(missing.items(), key=lambda item: -item[1])))


def compare(reference, inventory):
    require(identity(reference) == identity(inventory))
    first, last = reference.get('first'), reference.get('last')
    require(positive(first) and positive(last) and first <= last)
    args = reference['base'], reference['size'], stage_offsets(inventory)
    functions = reference.get('functions', [])
    return dict(first=first, last=last,
                instructions=measure(reference.get('instructions'), *args),
                functions=None if functions == [] else measure(functions, *args))


def static_inventory(header, data, entry, *, seeds=(), providers=()):
    """Recover emitted instruction boundaries from the actual owner spans."""
    import arm_modules
    import arm_native
    import arm_static
    from fex_regions_aot import decoder

    bindings = []
    package, _, bridges = arm_modules.extract(header, bindings=bindings)
    layout = struct.Struct('<8sIIQIIQQ32sI')
    *_, base, size, digest, _ = layout.unpack_from(package)
    require(not bridges and size == len(data) and digest == hashlib.sha256(data).digest())
    rows = arm_static.discover(data, base, entry, seeds=seeds, providers=providers)
    blocks, _, _ = arm_native.inventory(rows, len(rows))

    def pcs(code, pc):
        insns = list(decoder.disasm_lite(code, pc))
        require(sum(i[1] for i in insns) == len(code))
        return [i[0] for i in insns]

    spans, entries = struct.unpack_from('<II', package, layout.size)
    pos = layout.size + 8
    emitted = []
    for _ in range(spans):
        offset, length = struct.unpack_from('<II', package, pos)
        pos += 8
        code = bytes(package[pos:pos + length])
        require(length and len(code) == length and code == data[offset:offset + length])
        emitted.extend(pcs(code, base + offset))
        pos += length
    # No bridges or trained fallback hints in a static owner.
    require(package[pos + 8 * entries:] == bytes(12))
    # Split blocks can enter through their ordinary head with a short
    # budget too. Only actual interior bindings prove this resume path.
    names = dict(bindings)
    require(len(names) == entries and blocks.keys() <= names.keys() <= set(emitted))
    minimum = {}
    for head, seq in blocks.items():
        require(names[head] == f'b{head}')
        minimum[head] = len(seq)
        for insn, *_ in seq[1:]:
            if insn.address in names:
                require(names[insn.address] == f'r{head}')
                minimum[head] = minimum[insn.address] = 1
    require(minimum.keys() == names.keys())
    return dict(base=base, size=size, sha256=digest.hex(), emitted=emitted, public_entries=list(names),
                block_lengths=[[pc, minimum[pc]] for pc in names],
                discovered=[pc for r in rows for pc in pcs(bytes.fromhex(r['hex']), r['pc'])],
                lowered=[i.address for seq in blocks.values() for i, *_ in seq])


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('reference', type=Path)
    parser.add_argument('inventory', type=Path, help='stage JSON or static owner header with --entry')
    parser.add_argument('--rx', type=Path, help='loader-verified RX bytes')
    parser.add_argument('--entry', help='static entry PC')
    parser.add_argument('--n0', type=Path, help='raw N0 directory for instruction visits')
    args = parser.parse_args()
    try:
        reference = json.loads(args.reference.read_bytes())
        require(bool(args.rx) == (args.entry is not None or bool(args.n0)))
        if args.rx:
            data = args.rx.read_bytes()
            require(identity(reference) == (hashlib.sha256(data).hexdigest(), len(data)))
        if args.entry is not None:
            inventory = static_inventory(args.inventory, data, int(args.entry, 0))
        else:
            inventory = json.loads(args.inventory.read_bytes())
        if args.n0:
            from static_coverage_n0 import observations
            require('instructions' not in reference)
            reference['instructions'] = observations(args.n0, data, reference['base'],
                                                     reference['first'], reference['last'],
                                                     reference['executable_sha256'])
        report = compare(reference, inventory)
    except Exception:
        # Parser and decoder exceptions can contain private paths, bytes and PCs.
        parser.error('invalid or incompatible private coverage inputs or missing dependencies')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
