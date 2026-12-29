"""Propose unweighted dispatch roots from reachable code and immutable loader ranges."""
from struct import unpack_from

from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, X86_REG_RIP, X86_REG_RSP
from fex_regions_aot import LIMIT, REG, decoder

MAX_CASES = 256
MAX_SLOTS = 16384


def reg(op, size=8):
    return op.reg if op.type == X86_OP_REG and op.size == size else None


def memory(insn, op, size, base, index=0, scale=1):
    return (insn.addr_size == 8 and op.type == X86_OP_MEM and op.size == size and
            not op.mem.segment and op.mem.base == base and op.mem.index == index and
            (not index or op.mem.scale == scale))


def rip_base(insn):
    if insn.mnemonic == 'lea':
        dst, src = insn.operands
        if reg(dst) and memory(insn, src, 8, X86_REG_RIP):
            return reg(dst), insn.address + insn.size + src.mem.disp
    return None, None


def bounds(before, copies):
    """Unsigned fallthrough, with the original index or an exact zero-extending copy."""
    if len(before) < 2 or len(copies) > 1:
        return None
    check, branch = before[-2:]
    if branch.mnemonic not in ('ja', 'jae') or check.mnemonic not in ('cmp', 'sub'):
        return None
    src, limit = check.operands
    if not reg(src, src.size) or src.size not in (4, 8) or limit.type != X86_OP_IMM:
        return None
    count = limit.imm + (branch.mnemonic == 'ja')
    if not 0 < count <= MAX_CASES:
        return None
    if copies:
        move = copies[0]
        if move.mnemonic != 'mov':
            return None
        dst, value = move.operands
        if not reg(dst, src.size):
            return None
        if check.mnemonic == 'sub':
            # SUB destroys the index. Only accept an adjacent spill/reload
            # of the pre-subtraction value, with no intervening stack change.
            if (src.size != 8 or len(before) < 3 or before[-3].mnemonic != 'mov' or
                    not memory(move, value, 8, X86_REG_RSP) or src.reg == X86_REG_RSP):
                return None
            slot, saved = before[-3].operands
            if (reg(saved) != src.reg or not memory(before[-3], slot, 8, X86_REG_RSP)
                    or slot.mem.disp != value.mem.disp):
                return None
        elif reg(value, src.size) != src.reg:
            return None
        src = dst
    elif check.mnemonic != 'cmp' or src.size != 8:
        return None
    number = REG.get(check.reg_name(src.reg))
    if number is not None:
        return number, count


def switch(before, code):
    relative = [i.mnemonic for i in code[-4:]] == ['lea', 'movsxd', 'add', 'jmp']
    length = 4 if relative else 2
    if len(code) < length or code[-1].mnemonic != 'jmp':
        return
    table_reg, table = rip_base(code[-length])
    proof = bounds(before, code[:-length])
    if not table_reg or not proof:
        return
    number, count = proof
    jump = code[-1].operands[0]
    if relative:
        load, add = code[-3:-1]
        dst, operand = load.operands
        left, right = add.operands
        if (not reg(dst) or dst.reg == table_reg or reg(left) != dst.reg or
                reg(right) != table_reg or reg(jump) != dst.reg):
            return
        width = 4
    else:
        load, operand, width = code[-1], jump, 8
    if operand.type != X86_OP_MEM:
        return
    index = operand.mem.index
    if (not index or index == table_reg or operand.mem.disp or
            not memory(load, operand, width, table_reg, index, width)):
        return
    if REG.get(load.reg_name(index)) == number:
        return table, width, count


def ranges(snapshot):
    """Private ps5_native_text output. Each record is base, file size, then bytes."""
    pos = 0
    while pos < len(snapshot):
        if pos + 16 > len(snapshot):
            raise ValueError('short table header')
        address, size = unpack_from('<QQ', snapshot, pos)
        pos += 16
        if not 0 < size <= len(snapshot)-pos or address + size > LIMIT:
            raise ValueError('invalid table range')
        yield address, memoryview(snapshot)[pos:pos+size]
        pos += size


def read(regions, address, size):
    for start, data in regions:
        offset = address - start
        if 0 <= offset <= len(data)-size:
            return data[offset:offset+size]


def virtual(regions, code):
    if len(code) < 3 or code[-2].mnemonic != 'mov':
        return
    address, load, branch = code[-3:]
    receiver, obj = rip_base(address)
    dst, src = load.operands
    slot = branch.operands[0]
    if (not receiver or not reg(dst) or not memory(load, src, 8, receiver) or src.mem.disp or
            not memory(branch, slot, 8, dst.reg)):
        return
    disp = slot.mem.disp
    pointer = read(regions, obj, 8)
    if pointer and disp % 8 == 0 and 0 <= disp < MAX_CASES * 8:
        vptr = int.from_bytes(pointer, 'little')
        table = read(regions, vptr, disp + 8)
        if table:
            method = int.from_bytes(table[disp:], 'little')
            if not (obj <= method < obj+8 or vptr <= method < vptr+len(table)):
                return method


def targets(data, base, rows, *, readonly=()):
    """Propose starts only. Shared discovery checks decode, overlaps and recursion."""
    regions = ((base, data), *readonly)
    ends = {r['pc'] + len(r['hex']) // 2: r for r in rows}
    remaining = MAX_SLOTS
    for row in rows:
        raw = bytes.fromhex(row['hex'])
        # Every supported indirect CALL/JMP has opcode FF in its last instruction.
        if 0xff not in raw[-15:]:
            continue
        code = list(decoder.disasm(raw, row['pc']))
        if code[-1].mnemonic not in ('call', 'jmp'):
            continue
        if not remaining:
            return
        method = virtual(regions, code)
        if method is not None:
            remaining -= 1
            if base <= method < base + len(data):
                yield method - base, 'virtual-slot'
            continue
        guard = ends.get(row['pc'])
        if not guard or row['sources'] != ('continuation',):
            continue
        before = list(decoder.disasm(bytes.fromhex(guard['hex']), guard['pc']))
        spec = switch(before, code)
        if not spec:
            continue
        table, width, count = spec
        words = read(regions, table, width * count)
        if not words:
            continue
        if count > remaining:
            return
        remaining -= count
        for pos in range(0, len(words), width):
            value = int.from_bytes(words[pos:pos+width], 'little', signed=width == 4)
            target = (table if width == 4 else 0) + value
            if base <= target < base + len(data) and not table <= target < table + len(words):
                yield target - base, 'jump-table'
