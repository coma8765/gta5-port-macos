"""Lower two-operand packed SSE and immediate shuffles without clearing YMMH."""
from fex_regions_aot import X86_OP_MEM, require
from native_packed import NEON

BINARY = {
    'psubusb': 'd8', 'por': 'eb', 'pxor': 'ef', 'paddsw': 'ed', 'paddsb': 'ec',
    'pmaxub': 'de', 'paddw': 'fd', 'pmullw': 'd5', 'psubsb': 'e8', 'pand': 'db',
    'pcmpeqb': '74', 'pmaddubsw': '3804', 'paddusb': 'dc', 'pcmpgtb': '64',
    'pandn': 'df', 'psubw': 'f9', 'pmulhw': 'e5', 'paddb': 'fc',
    'punpcklbw': '60', 'punpcklwd': '61', 'punpckldq': '62', 'punpcklqdq': '6c',
    'punpckhbw': '68', 'punpckhwd': '69', 'punpckhdq': '6a', 'punpckhqdq': '6d',
    'packuswb': '67', 'packsswb': '63', 'pshufb': '3800',
}
SHIFTS = {'psraw': ('71', 4), 'psrlw': ('71', 2), 'psrldq': ('73', 3), 'pslldq': ('73', 7)}
SHUFFLES = {'pshufd': '66', 'pshufhw': 'f3', 'pshuflw': 'f2'}
OPS = {op: bytes.fromhex('660f' + code) for op, code in BINARY.items()}
OPS.update({op: bytes.fromhex('660f' + code) for op, (code, _) in SHIFTS.items()})
OPS.update({op: bytes.fromhex(prefix + '0f70') for op, prefix in SHUFFLES.items()})


def lower(v):
    op, args = v.i.mnemonic, v.i.operands
    require(op in OPS and v.opcode == OPS[op] and len(args) == (3 if op in SHUFFLES else 2))
    dst = v.vector(args[0])
    v.body.append('fp::LegacyXmm view{m};')
    if op in SHIFTS:
        require((v.i.modrm >> 3) & 7 == SHIFTS[op][1])
        imm = v.immediate()
        if op in ('psrlw', 'psraw'):
            direction = 'arithmetic' if op == 'psraw' else 'right'
            return v.finish(f'fp::packed_shift<false, 16, fp::Shift::{direction}>(view, {dst}, {dst}, {imm});')
        return v.finish(f'fp::byte_shift<false, {int(op == "pslldq")}, {imm}>(view, {dst}, {dst});')

    src = args[1]
    rhs = v.memory(src, 16, aligned=True) if src.type == X86_OP_MEM else v.vector(src)
    if op in SHUFFLES:
        # Immediate shuffles read only the source, even for a distinct destination.
        imm = v.immediate()
        if op == 'pshufd':
            return v.finish(f'fp::shuffle<false, false, true, {imm}>(view, {dst}, 0, {rhs});')
        return v.finish(f'fp::shuffle_words<false, {int(op == "pshufhw")}>(view, {dst}, {rhs}, {imm});')

    operands = f'view, {dst}, {dst}, {rhs}'
    vex = 'v' + op
    if vex in NEON:
        return v.finish(f'fp::neon_binary<false, detail::VectorKind::{NEON[vex]}>({operands});')
    if op == 'pmulhw':
        fn = 'word_product<false>'
    elif op in ('psubusb', 'pmaxub', 'paddsb', 'paddsw', 'psubsb', 'pmaddubsw'):
        fn = op
    else:
        fn = vex
    return v.finish(f'fp::packed_binary<false>({operands}, fp::{fn});')
