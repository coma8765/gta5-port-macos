"""MMX uses the physical x87 registers, independently of stack TOP."""
from fex_regions_aot import X86_OP_REG, X86_OP_MEM, require
from native_sse_packed import BINARY

PACKED = {op: bytes.fromhex('0f' + BINARY[op]) for op in (
    'paddsw', 'paddw', 'pmullw', 'pmulhw', 'psubw', 'pmaddubsw', 'pxor',
    'punpcklbw', 'punpcklwd', 'punpckldq', 'punpckhbw', 'punpckhwd', 'punpckhdq', 'packuswb')}
OPS = PACKED.keys() | {'movq', 'movd', 'psraw', 'psrlq'}


def lower(v):
    i = v.i
    op = i.mnemonic
    require(len(i.operands) == 2 and not v.w)
    dst, src = i.operands

    def reg(arg):
        require(arg.type == X86_OP_REG and arg.size == 8)
        name = i.reg_name(arg.reg)
        require(len(name) == 3 and name[:2] == 'mm' and name[2] in '01234567')
        return int(name[2])

    def bits(arg, size):
        if arg.type == X86_OP_MEM:
            return f'fp::mmx_read<{size}>({v.memory(arg, size)})'
        require(size == 8)
        return f'm.x87->regs[{reg(arg)}].significand'

    if op in ('movq', 'movd'):
        size = 8 if op == 'movq' else 4
        load, store = (b'\x0f\x6f', b'\x0f\x7f') if size == 8 else (b'\x0f\x6e', b'\x0f\x7e')
        require(v.opcode in (load, store))
        if dst.type == X86_OP_MEM:
            require(v.opcode == store)
            p = v.memory(dst, size, write=True)
            line = f'std::memcpy({p}, &m.x87->regs[{reg(src)}].significand, {size});'
        else:
            require(src.type != X86_OP_MEM or v.opcode == load)
            line = f'm.x87->put({reg(dst)}, {bits(src, size)});'
    elif op in ('psraw', 'psrlq'):
        arith = op == 'psraw'
        require(v.opcode == (b'\x0f\x71' if arith else b'\x0f\x73'))
        require(((i.modrm >> 3) & 7) == (4 if arith else 2))
        line = f'm.x87->put({reg(dst)}, fp::mmx_shift<{int(arith)}, {v.immediate()}>({bits(dst, 8)}));'
    else:
        require(op in PACKED and v.opcode == PACKED[op])
        if src.type == X86_OP_MEM:
            require(op in ('pmullw', 'pmulhw', 'paddw', 'paddsw'))
        code = BINARY[op]
        line = f'm.x87->put({reg(dst)}, fp::mmx_binary<0x{code}>({bits(dst, 8)}, {bits(src, 8)}));'
    # All guest memory must have been granted before changing x87 metadata.
    mode = 'true' if op == 'pmaddubsw' else ''
    v.body.append(f'if (!m.x87 || !m.x87->enter({mode})) return;')
    return v.finish(line)
