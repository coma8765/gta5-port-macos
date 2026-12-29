"""Legacy scalar SSE and packed double-precision OR."""
from fex_regions_aot import X86_OP_REG, require

OPS = {
    'cvtsd2si': b'\xf2\x0f\x2d', 'cvtss2si': b'\xf3\x0f\x2d', 'cvtsi2ss': b'\xf3\x0f\x2a',
    'addsd': b'\xf2\x0f\x58', 'subsd': b'\xf2\x0f\x5c', 'mulss': b'\xf3\x0f\x59',
    'sqrtsd': b'\xf2\x0f\x51', 'sqrtss': b'\xf3\x0f\x51', 'orpd': b'\x66\x0f\x56',
}


def lower(v):
    op, args = v.i.mnemonic, v.i.operands
    require(op in OPS and v.opcode == OPS[op] and len(args) == 2)
    dst, src = args
    if op in ('cvtsd2si', 'cvtss2si'):
        bits = 64 if v.w else 32
        require(dst.type == X86_OP_REG and dst.size == bits // 8)
        read = 'qword' if op == 'cvtsd2si' else 'word'
        # The owner passes zero when the FP environment is unavailable.
        v.body.append('if ((m.mxcsr & 0x1f80u) != 0x1f80u) return;')
        rhs = f'fp::{read}(m, {v.vector(src)})'
        return v.finish(f'{v.gpr(dst.reg)} = fp::legacy_integer<int{bits}_t>({rhs}, m.mxcsr);')
    d = v.vector(dst)
    if op == 'cvtsi2ss':
        require(src.type == X86_OP_REG and src.size == (8 if v.w else 4))
        value = f'int{src.size * 8}_t({v.gpr(src.reg)})'
        return v.finish(f'if (!fp::convert_signed<float>(m, {d}, {value})) return;')
    if op == 'orpd':
        p = v.memory(src, 16, aligned=True)
        return v.finish(f'fp::legacy_put(m, {d}, vorrq_u8(vld1q_u8(m.xmm + {16*d}), vld1q_u8({p})));')
    size = 8 if op.endswith('sd') else 4
    rhs = v.source(src, size)
    return v.finish(f'if (!fp::legacy_scalar<0x{v.opcode[-1]:02x}, uint{8*size}_t>(m, {d}, {rhs})) return;')
