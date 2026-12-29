"""Lower locked x86 memory updates and register XCHG."""
from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_OP_REG
from fex_regions_aot import literal, require


OPS = frozenset(('xchg', 'lock xchg', 'lock cmpxchg', 'lock cmpxchg16b', 'lock xadd',
                 'lock inc', 'lock dec', 'lock add', 'lock sub', 'lock and', 'lock or'))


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
    opcode = 2 if op in ('cmpxchg', 'cmpxchg16b', 'xadd') else 1
    prefix = bytes(i.bytes[:i.modrm_offset - opcode - bool(i.rex)])
    require(prefix in (lock + word, word + lock))
    out = [f'const auto addr = {address(dst)};']
    emit = out.append
    grant = f'uint64_t(addr), m.ram<true>(addr, {width})'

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

    unary = op in ('inc', 'dec')
    if unary:
        require(bits in (16, 32, 64))
        rhs = '1'
    else:
        src = args[1]
        require(src.size == width and bits in (8, 16, 32, 64))
        arithmetic = op in ('add', 'sub', 'and', 'or')
        if arithmetic:
            require(bits in (32, 64))
        if src.type == X86_OP_IMM:
            require(arithmetic and i.imm_size in (1, 4))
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
        fetch = {'inc': 'add', 'xadd': 'add', 'dec': 'sub', 'and': 'bit_and', 'or': 'bit_or'}.get(op, op)
        emit(f'const uint{bits}_t rhs = {rhs};')
        emit('auto observed = rhs;')
        emit(f'if (!integer::locked_fetch<integer::Fetch::{fetch}>({grant}, observed)) return;')
        if op in ('and', 'or'):
            symbol = '&' if op == 'and' else '|'
            emit(f'm.logic(observed {symbol} rhs, {bits});')
        else:
            emit(f'm.add(observed, rhs, {bits}, {int(fetch == "sub")}, {int(unary)});')
        if op == 'xadd':
            write_old(target)
    return out, [end], None
