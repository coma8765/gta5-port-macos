"""Propose compile-only starts from a private N0 inventory in observation order."""
from bisect import bisect_left
from pathlib import Path

from fex_regions_aot import COND, LIMIT, decoder, Unsupported


def _straight(insn, lower):
    if insn.mnemonic in ('call', 'ret', 'jmp') or insn.mnemonic in COND:
        return False
    try:
        _, edges, cond = lower(insn)
    except Unsupported:
        return False
    return cond is None and edges == [insn.address + insn.size]


class StartupText:
    """A separate raw, file-backed RX region at its runtime base."""
    def __init__(self, base, path):
        self.base = int(base, 0)
        path = Path(path)
        if not path.is_file() or not 0 < path.stat().st_size <= 64 << 20:
            raise ValueError('invalid startup text')
        with path.open('rb') as f:
            self.data = f.read((64 << 20) + 1)
        if not 0 < len(self.data) <= 64 << 20 or not 0 < self.base <= LIMIT - len(self.data):
            raise ValueError('invalid startup text range')
        self.extents = {}
        self.occupied = set()
        self.complete_ends = set()
        self.complete_starts = set()
        self.short_ends = set()
        self.short_prefixes = {}
        self.publications = []

    def match(self, pc, data):
        offset = pc - self.base
        if offset >= len(self.data) or offset + len(data) <= 0:
            return False
        # Every intersecting publication must fit and match, including
        # rejected records, unrelated overlaps and unselected hot rows.
        if offset < 0 or self.data[offset:offset + len(data)] != data:
            raise ValueError('startup text does not match inventory')
        return True

    def _bridge(self, pc, blocks, lower, *, allow_call=False):
        # The decoder gets at most one instruction from the image. Its
        # successor must already exist before any supplemental code is added.
        start = pc - self.base
        insn = next(decoder.disasm(self.data[start:start + 15], pc, 1), None)
        if not insn or insn.address != pc:
            return None
        end = pc + insn.size
        if end not in blocks or end not in self.complete_starts:
            return None
        # Disjoint publication ranges include rejected and empty records.
        # A start exactly at end belongs to the destination, outside the gap.
        index = bisect_left(self.publications, (end,))
        if index and self.publications[index - 1][1] > pc:
            return None
        if allow_call and insn.mnemonic == 'call':
            # A direct CALL can finish an isolated prefix only when both
            # targets have independent, complete compiled publications.
            # Use the ordinary stack guard and live RET, never a guessed PC.
            try:
                _, edges, cond = lower(insn)
            except Unsupported:
                return None
            if (cond is not None or len(edges) != 2 or edges[1] != end or
                    edges[0] not in blocks or edges[0] not in self.complete_starts):
                return None
        elif not _straight(insn, lower):
            return None
        return dict(pc=pc, hex=insn.bytes.hex(), insns=1, retired=0)

    def page_bridges(self, blocks, lower):
        # N0 may leave out a whole instruction that straddles a text page.
        # The published prefix can be in a compiled gameplay block or absent
        # from that cut. In the latter case, recover only a complete, isolated
        # prefix following an already compiled and count-matched publication.
        rows = []
        total = 0
        for seq in blocks.values():
            last, _, edges, cc = seq[-1]
            pc = last.address + last.size
            if cc is not None or edges != [pc] or last.mnemonic in ('jmp', 'call', 'ret'):
                continue
            if pc in self.short_ends:
                gap, count = pc, 1
            elif pc in self.complete_ends and pc in self.short_prefixes:
                gap, count = self.short_prefixes[pc]
            else:
                continue
            left = 4096 - gap % 4096
            if left >= 15:
                continue
            final = self._bridge(gap, blocks, lower, allow_call=gap != pc)
            if not final or len(final['hex']) <= 2 * left:
                continue
            data = self.data[pc - self.base:gap - self.base]
            if data:
                prefix = list(decoder.disasm(data, pc))
                if (len(prefix) != count - 1 or sum(i.size for i in prefix) != len(data) or
                        not all(_straight(i, lower) for i in prefix)):
                    continue
            rows.append(dict(pc=pc, hex=data.hex() + final['hex'], insns=count, retired=0))
            total += count
            if total > 1024:
                raise ValueError('excessive page bridges')
        return rows

    def fallthroughs(self, blocks, lower):
        # A matching publication bounds the byte interval but supplies no
        # instruction count, retirement credit or proof of control flow.
        rows = []
        for seq in blocks.values():
            last, _, edges, cc = seq[-1]
            pc = last.address + last.size
            # Only direct CALL lowering supplies [callee, return PC].
            # RET still reads and validates the actual guest target.
            direct_return = last.mnemonic == 'call' and len(edges) == 2 and edges[1] == pc
            if cc is None and not direct_return:
                continue
            if pc not in self.complete_ends or pc not in self.extents:
                continue
            end = pc + self.extents[pc]
            if pc in self.occupied or end in self.occupied:
                continue
            start = pc - self.base
            data = self.data[start:start + end - pc]
            if len(data) > 16 * 15:
                continue
            chunk = []
            for i in decoder.disasm(data, pc, 16):
                if i.address != pc or pc in self.occupied:
                    break
                try:
                    _, edges, cond = lower(i)
                except Unsupported:
                    break
                if cond is not None or edges != [pc + i.size] or i.mnemonic == 'jmp':
                    break
                chunk.append(dict(pc=pc, hex=i.bytes.hex(), insns=1, retired=0))
                pc += i.size
            if pc == end:
                if direct_return and cc is None and len(chunk) < 16:
                    bridge = self._bridge(end, blocks, lower)
                    if bridge:
                        chunk.append(bridge)
                rows.extend(chunk)
                if len(rows) > 1024:
                    raise ValueError('excessive startup fallthroughs')
        return rows


def _startup(shapes, rows, text=None):
    # Check *all* evidence, even records excluded by the gameplay cut or
    # rejected as incomplete. Sorted by start, the furthest-reaching prior
    # interval covers the entire overlap with already checked bytes.
    anchor, prior = 0, b''
    ordered = sorted(shapes)
    isolated = set()
    for index, (pc, _, data) in enumerate(ordered):
        if text:
            # Block all evidence bytes and every published start, even if
            # decoding fails. Merge ranges in start order for bounded lookup.
            end = pc + max(1, len(data))
            if ((not text.publications or text.publications[-1][1] <= pc) and
                    (index + 1 == len(ordered) or ordered[index + 1][0] >= end)):
                isolated.add(pc)
            if text.publications and text.publications[-1][1] >= pc:
                begin, previous = text.publications[-1]
                text.publications[-1] = (begin, max(previous, end))
            else:
                text.publications.append((pc, end))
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
        complete = n and data[0] != 0xcc and end == pc + len(data)
        if text and text.match(pc, data):
            if complete:
                text.extents[pc] = max(text.extents.get(pc, 0), len(data))
            if complete and count == n:
                text.complete_starts.add(pc)
                text.complete_ends.add(end)
            if complete and count + 1 == n:
                text.short_ends.add(end)
                if n <= 64 and pc in isolated and (pc, n, data) not in known:
                    text.short_prefixes[pc] = (end, n)
            # Never replace a reduced row, even one below the gameplay cut.
            if (pc, n, data) in known or (complete and count == n):
                text.occupied.update(a for a, *_ in decoder.disasm_lite(data, pc))
        if not complete or count != n or (pc, n, data) in known:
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


def hints(path: Path, rows, *, startup=None, text=None):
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
        startup.extend(_startup(shapes, rows, text))
    # Exclude repeated compilations from recency. Preserve original order
    # within the chosen tail. No bytes, counts or foreign cache are emitted.
    return list(starts)[-4096:]


def fallback_paths(path, text, blocks, reserved, lower):
    """Use logged checked-entry PCs as hints only. Never compile bytes from logs."""
    from collections import deque

    seeds = set()
    if path.stat().st_size > 64 << 20:
        raise ValueError('excessive fallback log')
    with path.open('rb') as log:
        for line in log:
            if not line.startswith((b'ARM_RESIDUAL ', b'ARM_CALLSITE ')):
                continue
            tag, *args = line.split()
            if (len(args) != (5 if tag == b'ARM_RESIDUAL' else 6) or
                    any(not s.isdigit() or len(s) > 20 or int(s) >= 1 << 64 for s in args)):
                raise ValueError('invalid fallback record')
            frame, pc, calls, *rest = map(int, args)
            retired, present = rest[-2:]
            if present not in (0, 1) or not calls or (len(rest) == 3 and rest[0] > calls):
                raise ValueError('invalid fallback counters')
            if retired and not present and text.base <= pc < text.base + len(text.data):
                seeds.add(pc)
                if len(seeds) > 8192:
                    raise ValueError('excessive fallback roots')
    if not seeds:
        raise ValueError('no in-image fallback roots')

    # Never overlap previously admitted code, bridge spans or partial N0
    # publications. Existing interior boundaries need only a resume entry.
    occupied = bytearray(len(text.data))
    for first, end in text.publications:
        lo, hi = max(0, first - text.base), min(len(occupied), end - text.base)
        if lo < hi:
            occupied[lo:hi] = bytes([1]) * (hi - lo)
    for pc, data in reserved:
        if not text.match(pc, data):
            raise ValueError('fallback span outside image')
        offset = pc - text.base
        occupied[offset:offset+len(data)] = bytes([1]) * len(data)
    known = {i.address for seq in blocks.values() for i, *_ in seq}
    pending = deque(sorted(seeds))
    seen, rows = set(), []
    while pending:
        pc = pending.popleft()
        off = pc - text.base
        if pc in seen or not 0 <= off < len(occupied):
            continue
        seen.add(pc)
        if occupied[off]:
            continue
        i = next(decoder.disasm(text.data[off:off+15], pc, 1), None)
        if i is None or any(occupied[off:off+i.size]):
            continue
        try:
            _, edges, _ = lower(i)
        except Unsupported:
            continue
        if len(rows) >= 65536:
            raise ValueError('excessive fallback expansion')
        occupied[off:off+i.size] = bytes([1]) * i.size
        rows.append(dict(pc=pc, hex=i.bytes.hex(), insns=1, retired=0))
        pending.extend(edges)
    return rows, seen & known
