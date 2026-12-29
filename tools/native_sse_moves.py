"""Legacy XMM transfers preserve YMMH, including on zero-extending loads."""
from fex_regions_aot import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, require


# Transfer width, load opcode, store opcode. MOVD with REX.W is also MOVQ.
MOVES = {
    'movups': (16, b'\x0f\x10', b'\x0f\x11'),
    'movaps': (16, b'\x0f\x28', b'\x0f\x29'),
    'movdqa': (16, b'\x66\x0f\x6f', b'\x66\x0f\x7f'),
    'movdqu': (16, b'\xf3\x0f\x6f', b'\xf3\x0f\x7f'),
    'movd': (4, b'\x66\x0f\x6e', b'\x66\x0f\x7e'),
    'movq': (8, b'\xf3\x0f\x7e', b'\x66\x0f\xd6'),
    'movss': (4, b'\xf3\x0f\x10', b'\xf3\x0f\x11'),
    'movsd': (8, b'\xf2\x0f\x10', b'\xf2\x0f\x11'),
    'movlps': (8, b'\x0f\x12', b'\x0f\x13'),
    'movhps': (8, b'\x0f\x16', b'\x0f\x17'),
    'movhpd': (8, b'\x66\x0f\x16', b'\x66\x0f\x17'),
}
INSERT = {'pinsrw': 2, 'pinsrd': 4, 'pinsrq': 8}
OPS = MOVES.keys() | INSERT.keys() | {'insertq', 'extrq', 'pmovmskb'}


def lower(v):
    op, args = v.i.mnemonic, v.i.operands
    if op in ('insertq', 'extrq'):
        extract = op == 'extrq'
        require(v.opcode == (b'\x66\x0f\x78' if extract else b'\xf2\x0f\x78'))
        require(len(args) == (3 if extract else 4) and args[-2].type == X86_OP_IMM and args[-2].size == 1)
        length, start = (args[-2].imm & 63) or 64, v.immediate() & 63
        require(length + start <= 64)  # Otherwise the result is undefined.
        dst = v.vector(args[0])
        if extract:
            require((v.i.modrm & 0xf8) == 0xc0)  # /0, XMM destination in r/m.
            return v.finish(f'fp::legacy_write(m, {dst}, (fp::qword(m, {dst}) >> {start}) & mask({length}));')
        return v.finish(f'fp::legacy_insertq<{length}, {start}>(m, {dst}, {v.vector(args[1])});')

    if op == 'pmovmskb':
        require(v.opcode == b'\x66\x0f\xd7' and len(args) == 2)
        require(args[0].type == X86_OP_REG and args[0].size == 4)
        return v.finish(f'{v.gpr(args[0].reg)} = fp::move_mask<false, 1>(m, {v.vector(args[1])});')

    if op in INSERT:
        size = INSERT[op]
        require(v.opcode == (b'\x66\x0f\xc4' if size == 2 else b'\x66\x0f\x3a\x22'))
        require(len(args) == 3 and (size == 2 or v.w == (size == 8)))
        dst, src, _ = args
        offset, merge = size * (v.immediate() & (16 // size - 1)), True
        gpr, aligned = True, False
    else:
        require(op in MOVES and len(args) == 2)
        dst, src = args
        size, load, store = MOVES[op]
        gpr = op in ('movd', 'movq') and v.opcode in MOVES['movd'][1:]
        if gpr:
            require(v.w == (size == 8))
            _, load, store = MOVES['movd']
        require(v.opcode in (load, store))
        aligned = op in ('movaps', 'movdqa')
        offset = 8 if op in ('movhps', 'movhpd') else 0
        if dst.type == X86_OP_MEM:
            require(v.opcode == store)
            p = v.memory(dst, size, write=True, aligned=aligned)
            return v.finish(f'std::memcpy({p}, m.xmm + {16*v.vector(src) + offset}, {size});')
        if gpr and v.opcode == store:
            require(dst.type == X86_OP_REG and dst.size == size)
            read = 'word' if size == 4 else 'qword'
            return v.finish(f'{v.gpr(dst.reg)} = fp::{read}(m, {v.vector(src)});')
        # MOVSS/SD merge only for register sources. MOVLPS/HPS/HPD always
        # preserve the other half of the destination.
        merge = op in ('movlps', 'movhps', 'movhpd') or (op in ('movss', 'movsd') and src.type == X86_OP_REG)
        require(src.type != X86_OP_MEM or v.opcode == load)

    if src.type == X86_OP_MEM:
        p = v.memory(src, size, aligned=aligned)
    elif gpr:
        require(src.type == X86_OP_REG and src.size == max(size, 4))
        p = f'&{v.gpr(src.reg)}'
    else:
        p = f'm.xmm + {16*v.vector(src)}'
    return v.finish(f'fp::legacy_load<{size}, {offset}, {int(merge)}>(m, {v.vector(dst)}, {p});')
