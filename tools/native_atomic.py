"""Lower locked x86 memory updates and register XCHG."""
from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_OP_REG
from fex_regions_aot import literal, require


BIT_STRINGS = frozenset(('lock btr', 'lock bts'))
LOGIC = {'and': '&', 'or': '|', 'xor': '^'}
OPS = BIT_STRINGS | frozenset(('xchg', 'lock xchg', 'lock cmpxchg', 'lock cmpxchg16b', 'lock xadd',
                              'lock inc', 'lock dec', 'lock add', 'lock sub', 'lock and', 'lock or', 'lock xor'))


def lower(i, address, reg):
    from native_integer import byte_lane, byte_read, byte_write

    op = i.mnemonic.removeprefix('lock ')
    args = i.operands
    end = i.address + i.size
    require(len(args) == (1 if op in ('cmpxchg16b', 'inc', 'dec') else 2))
    dst = args[0]
    width = dst.size
    bits = 8*width
    if dst.type == X86_OP_REG:
        # Both REX.W 90+rd and REX.W 87 /r exchange two full registers.
        require(i.mnemonic == 'xchg' and bits == 64 and i.size == 2 + bool(i.modrm_offset))
        require(args[1].type == X86_OP_REG and args[1].size == width)
        lhs, rhs = reg(dst.reg), reg(args[1].reg)
        return [f'const auto old = {lhs};', f'{lhs} = {rhs};', f'{rhs} = old;'], [end], None

    # Capstone merges redundant prefixes. Accept one LOCK and one word
    # override in either order, followed by at most one REX.
    require(dst.type == X86_OP_MEM)
    lock = b'' if i.mnemonic == 'xchg' else b'\xf0'
    word = b'\x66' if width == 2 else b''
    bit_string = i.mnemonic in BIT_STRINGS
    opcode = 2 if bit_string or op in ('cmpxchg', 'cmpxchg16b', 'xadd') else 1
    prefix = bytes(i.bytes[:i.modrm_offset - opcode - bool(i.rex)])
    require(prefix in (lock + word, word + lock))
    out = []
    emit = out.append
    grant = f'uint64_t(addr), m.ram<true>(addr, {width})'
    addr = address(dst)
    if bit_string:
        require(bits == 32)
        src = args[1]
        if src.type == X86_OP_REG:
            # Signed bit strings can select a word before the nominal base.
            # Shift first so even INT32_MIN and negative remainders are exact.
            require(src.size == width)
            emit(f'const int32_t index = int32_t({reg(src.reg)});')
            addr += ' + uint64_t((index >> 5) * 4)'
            bit = 'uint32_t(index) & 31'
        else:
            # Unlike a register offset, imm8 selects only within this word.
            require(src.type == X86_OP_IMM and i.imm_size == 1)
            bit = src.imm & 31
        fetch, operand = ('bit_or', 'bit') if op == 'bts' else ('bit_and', '~bit')
        emit(f'const auto addr = {addr};')
        emit(f'const uint32_t bit = 1u << ({bit});')
        emit(f'uint32_t observed = {operand};')
        emit(f'if (!integer::locked_fetch<integer::Fetch::{fetch}>({grant}, observed)) return;')
        emit('m.flags = (m.flags & ~1u) | ((observed & bit) != 0);')
        return out, [end], None

    emit(f'const auto addr = {addr};')
    if op == 'cmpxchg16b':
        require(width == 16)
        emit('const auto expected = (__uint128_t(m.r[2]) << 64) | m.r[0];')
        emit('const auto desired = (__uint128_t(m.r[1]) << 64) | m.r[3];')
        emit('auto observed = expected;')
        emit(f'if (!integer::locked_cmpxchg({grant}, observed, desired)) return;')
        emit('m.flags = (m.flags & ~64u) | ((observed == expected) << 6);')
        emit('m.r[0] = uint64_t(observed); m.r[2] = uint64_t(observed >> 64);')
        return out, [end], None

    def write_old(target):
        if bits == 8:
            emit(byte_write(target, 'observed'))
        elif bits == 16:
            emit(f'{target} = ({target} & ~mask(16)) | observed;')
        else:
            emit(f'{target} = observed;')

    require(bits in (8, 16, 32, 64))
    unary = op in ('inc', 'dec')
    if unary:
        rhs = '1'
    else:
        src = args[1]
        require(src.size == width)
        if src.type == X86_OP_IMM:
            require((op in ('add', 'sub') or op in LOGIC) and i.imm_size in (1, min(width, 4)))
            rhs = f'uint{bits}_t(sext({literal(src.imm)}, {8*i.imm_size}))'
        else:
            require(src.type == X86_OP_REG)
            target = byte_lane(i, src) if bits == 8 else reg(src.reg)
            rhs = byte_read(target) if bits == 8 else target

    if op == 'cmpxchg':
        emit(f'uint{bits}_t observed = m.r[0];')
        emit(f'if (!integer::locked_cmpxchg({grant}, observed, {rhs})) return;')
        emit(f'm.add(m.r[0], observed, {bits}, true);')
        # Only a failed dword compare clears the upper half of RAX.
        if bits == 32:
            emit('if (!(m.flags & 64)) m.r[0] = observed;')
        else:
            write_old((0, 0) if bits == 8 else 'm.r[0]')
    elif op == 'xchg':
        emit(f'uint{bits}_t observed = {rhs};')
        emit(f'if (!integer::locked_xchg({grant}, observed)) return;')
        write_old(target)
    else:
        # Derive all flags from the exact value returned by the atomic RMW.
        # XADD writes its input register only after capturing the address and sum.
        fetch = f'bit_{op}' if op in LOGIC else {'inc': 'add', 'xadd': 'add', 'dec': 'sub'}.get(op, op)
        emit(f'const uint{bits}_t rhs = {rhs};')
        emit('auto observed = rhs;')
        emit(f'if (!integer::locked_fetch<integer::Fetch::{fetch}>({grant}, observed)) return;')
        if op in LOGIC:
            emit(f'm.logic(observed {LOGIC[op]} rhs, {bits});')
        else:
            emit(f'm.add(observed, rhs, {bits}, {int(fetch == "sub")}, {int(unary)});')
        if op == 'xadd':
            write_old(target)
    return out, [end], None
