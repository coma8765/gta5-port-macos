"""Propose compile-only starts from a private N0 inventory in observation order."""
from pathlib import Path

from fex_regions_aot import LIMIT, decoder


def _startup(shapes, rows):
    # Check *all* evidence, even records excluded by the gameplay cut or
    # rejected as incomplete. Sorted by start, the furthest-reaching prior
    # interval covers the entire overlap with already checked bytes.
    anchor, prior = 0, b''
    for pc, _, data in sorted(shapes):
        offset = pc - anchor
        overlap = min(len(data), len(prior) - offset)
        if overlap > 0 and data[:overlap] != prior[offset:offset + overlap]:
            raise ValueError('conflicting instruction bytes')
        if data and offset + len(data) > len(prior):
            anchor, prior = pc, data

    known = {(r['pc'], r['insns'], bytes.fromhex(r['hex'])) for r in rows}
    widths, extras, total = {}, [], 0
    for pc, n, data in shapes:
        if not data:
            continue
        end, count = pc, 0
        for addr, size, _, _ in decoder.disasm_lite(data, pc):
            if addr != end or widths.setdefault(addr, size) != size:
                raise ValueError('inconsistent instruction boundaries')
            if len(widths) > 1 << 20:
                raise ValueError('excessive N0 instructions')
            end, count = addr + size, count + 1
        if (not n or data[0] == 0xcc or end != pc + len(data) or
                count != n or (pc, n, data) in known):
            continue
        total += n
        if len(extras) >= 1 << 16 or total > 1 << 18:
            raise ValueError('excessive startup inventory')
        extras.append(dict(pc=pc, insns=n, hex=data.hex(), retired=0))
    end = 0
    for addr in sorted(widths):
        if addr < end:
            raise ValueError('overlapping instructions')
        end = addr + widths[addr]
    return extras


def hints(path: Path, rows, *, startup=None):
    # N0 indexes emitted sites before the measured window too. The reduced
    # trace only retains sites hit in it. Late first discoveries that are
    # absent from that trace are candidates for cold transitions into play.
    if not path.is_file() or path.stat().st_size > 256 << 20 or not rows:
        raise ValueError('missing or oversized N0 inventory')
    expected = {r['id']: (r['pc'], r['insns'], r['hex']) for r in rows}
    if len(expected) != len(rows):
        raise ValueError('duplicate reduced site')
    used = {r['pc'] for r in rows}
    starts = {}
    shapes, size = {}, 0
    with path.open('rb') as f:
        for index, line in enumerate(iter(lambda: f.readline(8320), b'')):
            if len(line) >= 8320 or not line.endswith(b'\n') or index >= 1 << 23:
                raise ValueError('invalid N0 length')
            fields = line[:-1].split(b'\t')
            if len(fields) != 4 or not all(x.isdigit() and len(x) <= 20 for x in fields[:3]):
                raise ValueError('invalid N0 fields')
            key, pc, n = map(int, fields[:3])
            raw = fields[3].decode('ascii')
            data = bytes.fromhex(raw)
            if (index != key or not 0 < pc < LIMIT or pc + len(data) > LIMIT or
                    n > 255 or len(data) > 4096 or len(raw) != len(data) * 2):
                raise ValueError('invalid N0 site')
            if key in expected and expected.pop(key) != (pc, n, raw):
                raise ValueError('N0 inventory does not match reduced profile')
            if startup is not None and (pc, n, data) not in shapes:
                shapes[pc, n, data] = None
                size += len(data)
                if len(shapes) > 1 << 18 or size > 16 << 20:
                    raise ValueError('excessive N0 evidence')
            if pc not in used and n and data and data[0] != 0xcc:
                starts.setdefault(pc, None)
                if len(starts) > 1 << 20:
                    raise ValueError('excessive N0 candidates')
    if expected:
        raise ValueError('N0 inventory is incomplete')
    if startup is not None:
        startup.extend(_startup(shapes, rows))
    # Exclude repeated compilations from recency. Preserve original order
    # within the chosen tail. No bytes, counts or foreign cache are emitted.
    return list(starts)[-4096:]
