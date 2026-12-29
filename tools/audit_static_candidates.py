"""Count speculative call and loop targets outside the verified static inventory."""
import argparse
import json
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_64

from arm_static import discover
from native_warm import StartupText


def audit(data, base, entry, limit=None):
    stats = {}
    rows = discover(data, base, entry, limit, stats=stats)
    if limit is None:
        limit = len(data)
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    known = {pc for row in rows for pc, *_ in
             decoder.disasm_lite(bytes.fromhex(row['hex']), row['pc'])}
    # A linear sweep can mistake embedded data for code. Never feed these
    # speculative targets back into the compiler or assign execution weights.
    decoder.skipdata = True
    calls, loops = set(), set()
    pos = scanned = 0
    while pos < len(data) and scanned < limit:
        start = pos
        # Leave enough bytes for the last instruction in each batch.
        for pc, size, op, operand in decoder.disasm_lite(
                data[start:start + 4096 * 15], base + start, min(4096, limit - scanned)):
            pos = pc + size - base
            scanned += 1
            if not operand.startswith('0x') or not (op == 'call' or op.startswith('j')):
                continue
            target = int(operand, 16)
            if target in known or not base <= target < base + len(data):
                continue
            if op == 'call':
                calls.add(target)
            elif op != 'jmp' and 0 < pc - target <= 512:
                loops.add(target)
        if pos == start:
            break
    return dict(unverified_calls=len(calls), unverified_loops=len(loops),
                unique_candidates=len(calls | loops), scanned=scanned,
                incomplete=bool(stats['capped'] or pos < len(data)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('text', type=Path)
    parser.add_argument('base', type=lambda s: int(s, 0))
    parser.add_argument('entry', type=lambda s: int(s, 0))
    args = parser.parse_args()
    text = StartupText(str(args.base), args.text)
    print(json.dumps(audit(text.data, text.base, args.entry)))
