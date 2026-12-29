"""Additional static starts from bounded, read-only relative jump tables."""
from bisect import bisect_right
from operator import itemgetter
from struct import iter_unpack

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from capstone.x86_const import (X86_INS_CMPXCHG, X86_INS_JA, X86_INS_JAE, X86_INS_JMP,
                                X86_INS_RDPKRU, X86_INS_XLATB, X86_OP_IMM, X86_OP_MEM, X86_OP_REG)

from arm_tables import MAX_CASES, MAX_SLOTS, bounds, memory, read, reg, rip_base
from fex_regions_aot import REG, decoder

_ALIASES = {**REG, 'ah': 0, 'ch': 1, 'dh': 2, 'bh': 3}


def _writer(code, end, register):
    """Include implicit and partial writes, even through a high-byte alias."""
    family = _ALIASES[code[-1].reg_name(register)]
    for pos in range(end - 1, -1, -1):
        insn = code[pos]
        # Capstone 5 omits implicit GPR writes for these operations.
        if insn.id in (X86_INS_CMPXCHG, X86_INS_RDPKRU, X86_INS_XLATB):
            return pos
        if any(_ALIASES.get(insn.reg_name(r)) == family for r in insn.regs_access()[1]):
            return pos
        # Some explicit destinations (e.g. RDSSP) have no access metadata.
        if any(op.type == X86_OP_REG and not op.access and
               _ALIASES.get(insn.reg_name(op.reg)) == family for op in insn.operands):
            return pos


def _dispatch(code):
    """Trace JMP through the last ADD to its RIP-relative base and signed offset."""
    jump = code[-1]
    if jump.mnemonic != 'jmp' or any(jump.prefix) or not reg(jump.operands[0]):
        return
    result = jump.operands[0].reg
    add = _writer(code, len(code) - 1, result)
    if add is None or code[add].mnemonic != 'add':
        return
    left, right = code[add].operands
    if reg(left) != result or not reg(right) or left.reg == right.reg:
        return
    # Either operand may hold the base. It must precede and feed the load.
    lea, load = _writer(code, add, left.reg), _writer(code, add, right.reg)
    if lea is None or load is None or lea == load:
        return
    if lea > load:
        lea, load, left, right = load, lea, right, left
    ptr, table = rip_base(code[lea])
    if ptr != left.reg or table % 4 or code[load].mnemonic != 'movsxd':
        return
    dst, src = code[load].operands
    if reg(dst) != right.reg or src.type != X86_OP_MEM:
        return
    index = src.mem.index
    # A scaled SIB with no index can decode to the nonzero pseudo-register RIZ.
    if (index != ptr and code[load].reg_name(index) in REG and not src.mem.disp and
            memory(code[load], src, 4, ptr, index, 4)):
        return table, index, load


def _count(code, index, load, guard):
    pos = _writer(code, load, index)
    if guard and (pos is None or pos == 0):
        # Only a fallthrough with the original index or an immediate exact copy.
        before = list(decoder.disasm(bytes.fromhex(guard['hex']), guard['pc']))
        bound = bounds(before, code[:1] if pos == 0 else ())
        if bound and bound[0] == REG[code[-1].reg_name(index)]:
            return bound[1]
    if pos is None or code[pos].mnemonic not in ('and', 'movzx'):
        return
    insn = code[pos]
    dst, src = insn.operands
    if dst.type != X86_OP_REG or dst.size not in (4, 8):
        return
    if insn.mnemonic == 'and' and src.type == X86_OP_IMM:
        mask = src.imm
        if 0 < mask < MAX_CASES and mask & (mask + 1) == 0:
            return mask + 1
    if insn.mnemonic == 'movzx' and src.size == 1:
        return 256


class StrictSwitches:
    """One instance per image. Charge complete tables once across discovery rounds."""

    def __init__(self, readonly, frames):
        self.readonly = tuple((a, memoryview(buf)) for a, buf in readonly)
        self.frames = tuple(frames)
        self.remaining = MAX_SLOTS
        self._seen = set()
        self._references = set()
        self._boundaries = {}
        self._decoder = Cs(CS_ARCH_X86, CS_MODE_64)
        end = 0
        for start, buf in self.readonly:
            if start < end or not isinstance(buf.obj, bytes):
                self.remaining = 0
            end = start + len(buf)
        end = 0
        for start, stop in self.frames:
            if not end <= start < stop:
                self.remaining = 0
            end = stop

    def _starts(self, data, start, stop):
        # A separate linear decode validates boundaries without proposing the
        # whole function. Limit Capstone's allocation even for large frames.
        if start not in self._boundaries:
            marks = bytearray(stop - start)
            pos = start
            while pos < stop:
                previous = pos
                chunk = data[pos:min(stop, pos + 4096 * 15)]
                for pc, size, _, _ in self._decoder.disasm_lite(chunk, pos, 4096):
                    marks[pc - start] = size
                    pos += size
                if pos == previous:
                    break
            self._boundaries[start] = marks if pos == stop else None
        return self._boundaries[start]

    def __call__(self, data, base, rows):
        if self.remaining < 2 or not self.frames or not self.readonly or self.frames[-1][1] > len(data):
            return
        if any(a < base + len(data) and a + len(buf) > base for a, buf in self.readonly):
            return
        guards, jumps = {}, []
        for row in rows:
            branch = row['branch']
            if not branch:
                continue
            end = row['pc'] + len(row['hex']) // 2
            if branch == (X86_INS_JMP, None) and end not in self._seen:
                self._seen.add(end)
                jumps.append(row)
            elif branch[0] in (X86_INS_JA, X86_INS_JAE):
                guards[end] = row

        candidates = []
        for row in jumps:
            code = list(decoder.disasm(bytes.fromhex(row['hex']), row['pc']))
            spec = _dispatch(code) if code else None
            if not spec:
                continue
            table, index, load = spec
            self._references.add(table)
            pc = row['pc'] - base
            frame = bisect_right(self.frames, pc, key=itemgetter(0)) - 1
            if frame < 0:
                continue
            start, stop = self.frames[frame]
            if pc + len(row['hex']) // 2 > stop:
                continue
            guard = guards.get(row['pc']) if row['sources'] == ('continuation',) else None
            if guard and guard['pc'] < base + start:
                guard = None
            count = _count(code, index, load, guard)
            if count and 2 <= count <= MAX_CASES:
                candidates.append((pc, code[-1].address - base, start, stop, table, count))

        references = sorted(self._references)
        for pc, jump, start, stop, table, count in sorted(candidates):
            nxt = bisect_right(references, table)
            if count > self.remaining or nxt < len(references) and references[nxt] < table + 4 * count:
                continue
            raw = read(self.readonly, table, 4 * count)
            if not raw:
                continue
            self.remaining -= count
            targets = {table + delta - base for delta, in iter_unpack('<i', raw)}
            if not all(start <= q < stop for q in targets):
                continue
            marks = self._starts(data, start, stop)
            if not marks or not marks[pc - start] or not marks[jump - start]:
                continue
            if all(rows.compatible(q, marks[q - start]) for q in targets):
                for target in sorted(targets):
                    yield target, 'jump-table'
