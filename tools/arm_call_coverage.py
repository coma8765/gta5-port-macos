"""Offline #1264 coverage of observed CALL destinations. Never emit private PCs."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import struct

import arm_runtime_criteria as criteria
from static_coverage import identity, measure, require, stage_offsets

FRAME, REFERENCE, INDIRECT = 1 << 63, 1 << 62, 1 << 61


def reference_call(pc, target, opcode, base, rx):
    from fex_regions_aot import decoder, X86_OP_IMM
    offset = pc - base
    if not 0 <= offset < len(rx):
        # Only an unprefixed service trap or near RET is known outside RX.
        require(opcode in (0xcc, 0xc3) and pc < 1 << 47)
        return None
    require(rx[offset] == opcode)
    op = next(decoder.disasm(rx[offset:offset+15], pc, count=1), None)
    require(op is not None and op.mnemonic != 'lcall')
    if op.mnemonic != 'call':
        return None
    require(0 < target < 1 << 47)
    if op.operands[0].type == X86_OP_IMM:
        require(target == op.operands[0].imm)
    return target


def observations(words, rows, base, rx, first=1881, last=1940):
    stream = iter(words)
    counts, kinds = Counter(), Counter()
    require(next(stream, None) == FRAME | (first-1))
    for seq in range(first, last+1):
        prior, current = rows['FEX_FRAME'][seq-2:seq]
        before, after = rows['ARM_NATIVE'][seq-2:seq]
        delta = [a-b for a, b in zip(current, prior, strict=True)]
        # No checked retirements or other unattributed native execution.
        require(after[7] == before[7] and delta[2] == after[3]-before[3])
        refs = retired = 0
        for word in stream:
            if word & FRAME:
                require(word == FRAME | seq)
                break
            if word & REFERENCE:
                refs += 1
                count = word ^ REFERENCE
                require(count in (0, 1))
                pc, target, opcode = (next(stream, None) for _ in range(3))
                require(opcode is not None)
                if count:
                    retired += 1
                    dest = reference_call(pc, target, opcode, base, rx)
                    if dest is not None:
                        counts[dest] += 1
                        kinds['reference'] += 1
            else:
                dest = word & ~INDIRECT
                require(0 < dest < 1 << 47)
                counts[dest] += 1
                kinds['indirect' if word & INDIRECT else 'direct'] += 1
        else:
            raise ValueError('missing frame')
        require(refs == delta[19] and delta[1] == delta[2] + retired + sum(delta[21:24]))
    require(next(stream, None) is None and counts)
    return counts, kinds


def coverage(counts, inventory):
    base, size = inventory['base'], inventory['size']
    stages = stage_offsets(inventory)
    public = {pc-base for pc in inventory['public_entries']}
    require(public <= stages['emitted'])
    # Emitted interior PCs are not automatically dispatcher entry points.
    require(stages.pop('runtime_reachable') is None)
    stages['public_entry'] = public
    stages['runtime_reachable'] = None
    return measure([[k, v] for k, v in counts.items()], base, size, stages)


def complete_trace(lines, expected=60):
    require([s for s in lines if s.startswith('ARM_PRIVATE_TRACE ')] == ['ARM_PRIVATE_TRACE status=complete'] * expected)


def collect(run, inventory, rx, trained):
    import arm_modules
    require('#define PS5_ARM_CALL_PLAN 1' in trained.read_text().splitlines())
    package, _, _ = arm_modules.extract(trained)
    *_, base, size, digest, _ = struct.unpack_from('<8sIIQIIQQ32sI', package)
    require(base == inventory['base'] and (digest.hex(), size) == identity(inventory))
    from fex_compare import identity as replay
    inputs, terminal, frames, _ = replay(run)
    require(len(frames) == terminal['submissions_returned'] == 1940 and inputs['frame_lag'] == 1 and
            terminal['source_unchanged'] is True and terminal['reason'] == 'live_frame_limit')
    require(identity(inventory) == (hashlib.sha256(rx).hexdigest(), len(rx)))
    lines = (run / 'stderr.log').read_text().splitlines()
    complete_trace(lines)
    rows, _ = criteria.parse(lines, 1940)
    list(criteria.dispatches(rows))
    counts, kinds = Counter(), Counter()
    for seq in range(1881, 1941):
        path = run / f'calls.bin.{seq}'
        require(path.stat().st_size <= 8_000_000 * 8)
        words = (w for w, in struct.iter_unpack('<Q', path.read_bytes()))
        events, sources = observations(words, rows, base, rx, seq, seq)
        counts.update(events)
        kinds.update(sources)
    return counts, kinds


def report(run, inventory, rx, trained):
    counts, kinds = collect(run, inventory, rx, trained)
    return dict(first=1881, last=1940, calls=kinds, functions=coverage(counts, inventory))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('run', 'inventory', 'rx', 'trained'):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    try:
        result = report(args.run, json.loads(args.inventory.read_bytes()), args.rx.read_bytes(), args.trained)
    except (ValueError, OSError, TypeError, KeyError, IndexError, struct.error):
        parser.error('incomplete or incompatible call evidence')
    print(json.dumps(result, indent=2))
