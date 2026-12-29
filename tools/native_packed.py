"""Generate checked VEX integer and bitwise operations over split AVX banks."""
from fex_regions_aot import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, require
from native_vex import Vex

# VPMOVSX and VPMOVZX share the same six element-size pairs in opcode order.
BITS = {'b': 8, 'w': 16, 'd': 32, 'q': 64}
WIDEN = {f'vpmov{kind}{pair}': (2, 1, opcode)
         for kind, base in (('sx', 0x20), ('zx', 0x30))
         for opcode, pair in enumerate(('bw', 'bd', 'bq', 'wd', 'wq', 'dq'), base)}

CRYPTO = {
    'vaesimc': (2, 1, 0xdb), 'vaesenc': (2, 1, 0xdc), 'vaesenclast': (2, 1, 0xdd),
    'vaesdec': (2, 1, 0xde), 'vaesdeclast': (2, 1, 0xdf),
    'vaeskeygenassist': (3, 1, 0xdf), 'vpclmulqdq': (3, 1, 0x44),
}

# Opcode map, mandatory prefix, opcode. Shared shift opcodes are replaced
# below for their immediate group encodings (which use VEX.vvvv as dst).
OPS = {
    'vpsllw': (1, 1, 0xf1), 'vpslld': (1, 1, 0xf2), 'vpslldq': (1, 1, 0x73),
    'vpsrlw': (1, 1, 0xd1), 'vpsrld': (1, 1, 0xd2), 'vpsrldq': (1, 1, 0x73),
    'vpsllq': (1, 1, 0xf3), 'vpsrlq': (1, 1, 0xd3),
    'vpsraw': (1, 1, 0xe1), 'vpsrad': (1, 1, 0xe2),
    'vpsllvd': (2, 1, 0x47), 'vpsrlvd': (2, 1, 0x45), 'vpsravd': (2, 1, 0x46),
    'vpsllvq': (2, 1, 0x47), 'vpsrlvq': (2, 1, 0x45),
    'vpminub': (1, 1, 0xda), 'vpmaxub': (1, 1, 0xde), 'vpminsw': (1, 1, 0xea), 'vpmaxsw': (1, 1, 0xee),
    'vpminsb': (2, 1, 0x38), 'vpminsd': (2, 1, 0x39), 'vpminuw': (2, 1, 0x3a), 'vpminud': (2, 1, 0x3b),
    'vpmaxsb': (2, 1, 0x3c), 'vpmaxsd': (2, 1, 0x3d), 'vpmaxuw': (2, 1, 0x3e), 'vpmaxud': (2, 1, 0x3f),
    'vpcmpeqb': (1, 1, 0x74), 'vpcmpeqw': (1, 1, 0x75), 'vpcmpeqd': (1, 1, 0x76),
    'vpcmpeqq': (2, 1, 0x29), 'vpcmpgtb': (1, 1, 0x64),
    'vpcmpgtw': (1, 1, 0x65), 'vpcmpgtd': (1, 1, 0x66), 'vpcmpgtq': (2, 1, 0x37),
    'vpaddb': (1, 1, 0xfc), 'vpaddw': (1, 1, 0xfd), 'vpaddd': (1, 1, 0xfe),
    'vpaddq': (1, 1, 0xd4), 'vpsubw': (1, 1, 0xf9), 'vpsubd': (1, 1, 0xfa),
    'vpsubb': (1, 1, 0xf8), 'vpsubq': (1, 1, 0xfb),
    'vpaddusb': (1, 1, 0xdc), 'vpsubusb': (1, 1, 0xd8), 'vpsubusw': (1, 1, 0xd9),
    'vpavgb': (1, 1, 0xe0), 'vpavgw': (1, 1, 0xe3),
    'vpmullw': (1, 1, 0xd5), 'vpmulld': (2, 1, 0x40),
    'vpmuldq': (2, 1, 0x28), 'vpmuludq': (1, 1, 0xf4),
    'vphaddw': (2, 1, 0x01), 'vphaddd': (2, 1, 0x02), 'vphsubd': (2, 1, 0x06),
    'vpsignb': (2, 1, 0x08), 'vpmaddubsw': (2, 1, 0x04), 'vpmulhuw': (1, 1, 0xe4),
    'vpsadbw': (1, 1, 0xf6), 'vphminposuw': (2, 1, 0x41),
    'vpabsb': (2, 1, 0x1c), 'vpabsw': (2, 1, 0x1d), 'vpabsd': (2, 1, 0x1e),
    'vpmaddwd': (1, 1, 0xf5), 'vpmulhw': (1, 1, 0xe5),
    'vpermq': (3, 1, 0x00), 'vpermpd': (3, 1, 0x01),
    'vpermps': (2, 1, 0x16), 'vpermd': (2, 1, 0x36),
    'vpcmpestri': (3, 1, 0x61), 'vpcmpistrm': (3, 1, 0x62), 'vpcmpistri': (3, 1, 0x63),
    **WIDEN,
    'vpackssdw': (1, 1, 0x6b), 'vpacksswb': (1, 1, 0x63),
    'vpackuswb': (1, 1, 0x67), 'vpackusdw': (2, 1, 0x2b),
    'vpunpcklbw': (1, 1, 0x60), 'vpunpckhbw': (1, 1, 0x68),
    'vpunpcklwd': (1, 1, 0x61), 'vpunpckhwd': (1, 1, 0x69),
    'vpunpckldq': (1, 1, 0x62), 'vpunpckhdq': (1, 1, 0x6a),
    'vpunpcklqdq': (1, 1, 0x6c), 'vpunpckhqdq': (1, 1, 0x6d), 'vmovlhps': (1, 0, 0x16),
    'vunpcklps': (1, 0, 0x14), 'vunpckhps': (1, 0, 0x15),
    'vunpcklpd': (1, 1, 0x14), 'vunpckhpd': (1, 1, 0x15),
    'vpshufb': (2, 1, 0x00), 'vpshufd': (1, 1, 0x70), 'vmovshdup': (1, 2, 0x16),
    'vpshufhw': (1, 2, 0x70), 'vpshuflw': (1, 3, 0x70), 'vmovsldup': (1, 2, 0x12),
    'vshufps': (1, 0, 0xc6), 'vshufpd': (1, 1, 0xc6), 'vperm2i128': (3, 1, 0x46),
    'vperm2f128': (3, 1, 0x06), 'vpalignr': (3, 1, 0x0f),
    'vpermilps': (3, 1, 0x04), 'vpermilpd': (3, 1, 0x05),
    'vpblendw': (3, 1, 0x0e), 'vpblendd': (3, 1, 0x02),
    'vblendps': (3, 1, 0x0c), 'vblendpd': (3, 1, 0x0d),
    'vblendvps': (3, 1, 0x4a), 'vblendvpd': (3, 1, 0x4b), 'vpblendvb': (3, 1, 0x4c),
    'vpand': (1, 1, 0xdb), 'vpxor': (1, 1, 0xef), 'vpor': (1, 1, 0xeb),
    'vpandn': (1, 1, 0xdf), 'vandnps': (1, 0, 0x55), 'vandnpd': (1, 1, 0x55),
    'vandps': (1, 0, 0x54), 'vandpd': (1, 1, 0x54),
    'vxorps': (1, 0, 0x57), 'vxorpd': (1, 1, 0x57),
    'vorps': (1, 0, 0x56), 'vorpd': (1, 1, 0x56),
    'vmovmskps': (1, 0, 0x50), 'vmovmskpd': (1, 1, 0x50),
    'vpmovmskb': (1, 1, 0xd7),
    'vptest': (2, 1, 0x17), 'vtestps': (2, 1, 0x0e), 'vtestpd': (2, 1, 0x0f),
    **CRYPTO,
}

# Existing non-saturating kernels shared with the checked backend.
NEON = {
    'vpaddb': 'add_bytes', 'vpaddw': 'add_words', 'vpaddd': 'add', 'vpaddq': 'add_qwords',
    'vpsubb': 'subtract_bytes', 'vpsubq': 'subtract_qwords', 'vpsadbw': 'sad_bytes',
    'vpmulld': 'multiply_low', 'vphaddd': 'horizontal_add',
    'vpsubw': 'subtract_words', 'vpsubd': 'subtract', 'vpminud': 'minimum', 'vpmaxud': 'maximum',
    'vpcmpeqb': 'equal_bytes', 'vpcmpeqw': 'equal_words', 'vpcmpeqd': 'equal', 'vpcmpeqq': 'equal_qwords',
    'vpunpcklbw': 'unpack_low_bytes', 'vpunpckhbw': 'unpack_high_bytes',
    'vpunpcklwd': 'unpack_low_words', 'vpunpckhwd': 'unpack_high_words',
    'vpunpckldq': 'unpack_low', 'vpunpckhdq': 'unpack_high',
    'vunpcklps': 'unpack_low', 'vunpckhps': 'unpack_high',
    'vpsllvd': 'shift_left', 'vpsrlvd': 'shift_right', 'vpsravd': 'arithmetic_dword_shift',
    'vpand': 'bit_and', 'vandps': 'bit_and', 'vandpd': 'bit_and',
    'vpor': 'bit_or', 'vorps': 'bit_or', 'vorpd': 'bit_or',
    'vpxor': 'xor_bits', 'vxorps': 'xor_bits', 'vxorpd': 'xor_bits',
    'vpandn': 'and_not', 'vandnps': 'and_not', 'vandnpd': 'and_not',
}
SHIFTS = {'vpsllw': (16, 'left', 6), 'vpsrlw': (16, 'right', 2), 'vpsraw': (16, 'arithmetic', 4),
          'vpslld': (32, 'left', 6), 'vpsrld': (32, 'right', 2), 'vpsrad': (32, 'arithmetic', 4),
          'vpsllq': (64, 'left', 6), 'vpsrlq': (64, 'right', 2)}
ABS = {'vpabsb': 8, 'vpabsw': 16, 'vpabsd': 32}
MASKS = {'vblendvps': 32, 'vblendvpd': 64, 'vpblendvb': 8}
BLENDS = {'vpblendw': 16, 'vpblendd': 32, 'vblendps': 32, 'vblendpd': 64}
DUPLICATES = {'vmovshdup': 0xf5, 'vmovsldup': 0xa0}
PERMUTES = ('vpshufd', 'vpermilps', 'vpermilpd')
MOVE_MASKS = {'vpmovmskb': 1, 'vmovmskps': 4, 'vmovmskpd': 8}
TESTS = {'vptest': 0, 'vtestps': 4, 'vtestpd': 8}


def crypto(vex, op, args):
    unary = op in ('vaesimc', 'vaeskeygenassist')
    immediate = vex.table == 3
    inputs = 1 if unary else 2
    require(not vex.wide and len(args) == 1 + inputs + immediate)
    if unary:
        vex.reserved()
    dst = vex.vector(args[0])
    lhs = 0 if unary else vex.vector(args[1])
    src = args[inputs]
    if op == 'vaeskeygenassist':
        require(src.type == X86_OP_REG)
    elif op in ('vaesdec', 'vaesdeclast') and src.type == X86_OP_REG:
        # Checked register decrypt rounds still read the old destination.
        require(dst == lhs)
    kind = f'vex128::Op::{op[1:]}'
    vex.body.append(f'if (!vex128::available || !vex128::guest.supports({kind})) return;')
    rhs = vex.source(src)
    imm = vex.immediate() if immediate else 0
    return vex.finish(f'if (!fp::crypto<{kind}>(m, {dst}, {lhs}, {rhs}, {imm})) return;')


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    require(op in OPS)
    vex = Vex(i, operand)
    wide, vector, source = vex.wide, vex.vector, vex.source
    encoding = OPS[op]
    # Map 2 uses an explicit index vector. Map 3 reserves VEX.vvvv and
    # supplies the four lane selectors in an immediate.
    variable = op == 'vpermilps' and vex.table == 2
    unary = op in DUPLICATES or (op in PERMUTES and not variable)
    if variable:
        encoding = (2, 1, 0x0c)
    if op in SHIFTS and len(args) == 3 and args[2].type == X86_OP_IMM:
        bits, _, group = SHIFTS[op]
        encoding = (1, 1, {16: 0x71, 32: 0x72, 64: 0x73}[bits])
        require((i.modrm >> 3) & 7 == group)
    require((vex.table, vex.ctrl & 3, vex.opcode) == encoding)
    require(op in WIDEN or vex.w == (op in ('vpermq', 'vpermpd', 'vpsllvq', 'vpsrlvq')))
    if op in CRYPTO:
        return crypto(vex, op, args)
    if op in ('vpcmpestri', 'vpcmpistrm', 'vpcmpistri'):
        require(not wide and len(args) == 3)
        vex.reserved()
        lhs, rhs = vector(args[0]), vector(args[1])
        lengths = ', uint32_t(m.r[0]), uint32_t(m.r[2])' if op == 'vpcmpestri' else ''
        vex.body.append(f'const auto cmp = fp::string_compare<{vex.immediate()}>(m, {lhs}, {rhs}, m.flags{lengths});')
        vex.body.append('m.flags = cmp.flags;')
        return vex.finish('fp::load<false>(m, 0, cmp.mask().data());' if op == 'vpcmpistrm' else 'm.r[1] = cmp.index();')

    if (op in WIDEN or op in ABS or op in DUPLICATES or op in MOVE_MASKS or
            op in TESTS or op == 'vphminposuw'):
        require(len(args) == 2)
        vex.reserved()
    elif op in MASKS or op in BLENDS or op in ('vshufps', 'vshufpd', 'vperm2i128', 'vperm2f128', 'vpalignr'):
        require(len(args) == 4)
    else:
        require(len(args) == 3)
        if unary or op in ('vpermq', 'vpermpd', 'vpshufhw', 'vpshuflw'):
            vex.reserved()

    if op in MOVE_MASKS:
        dst, src = args
        require(dst.type == X86_OP_REG and dst.size == 4)
        return vex.finish(f'{vex.gpr(dst.reg)} = fp::move_mask<{wide}, {MOVE_MASKS[op]}>(m, {vector(src)});')

    dst = vector(args[0])
    if op in TESTS:
        line = f'm.flags = fp::vtest<{wide}, {TESTS[op]}>(m, {dst}, {source(args[1])}, m.flags);'
    elif op in ABS:
        line = f'fp::absolute<{wide}, {ABS[op]}>(m, {dst}, {source(args[1])});'
    elif op == 'vphminposuw':
        require(not wide)
        line = f'fp::vphminposuw(m, {dst}, {source(args[1])});'
    elif op in WIDEN:
        # W is ignored. Even a YMM result uses at most an XMM source.
        small, large = BITS[op[-2]], BITS[op[-1]]
        rhs = source(args[1], vex.width * small // large)
        sign = 'u' if op.startswith('vpmovzx') else ''
        line = f'fp::extend<{sign}int{small}_t, {sign}int{large}_t, {wide}>(m, {dst}, {rhs});'
    elif op in SHIFTS:
        bits, direction, _ = SHIFTS[op]
        src, shift = vector(args[1]), args[2]
        if shift.type == X86_OP_IMM:
            count = vex.immediate()
        elif shift.type == X86_OP_MEM:
            # Prove all 16 bytes even though only the low qword contributes.
            source(shift, 16)
            vex.body.append('uint64_t count; std::memcpy(&count, p, 8);')
            count = 'count'
        else:
            count = f'fp::qword(m, {vector(shift, 16)})'
        line = f'fp::packed_shift<{wide}, {bits}, fp::Shift::{direction}>(m, {dst}, {src}, {count});'
    elif op in ('vpslldq', 'vpsrldq'):
        left = int(op == 'vpslldq')
        line = f'fp::byte_shift<{wide}, {left}, {vex.immediate()}>(m, {dst}, {vector(args[1])});'
    elif op in ('vpermq', 'vpermpd'):
        require(wide)
        line = f'fp::vpermq(m, {dst}, {source(args[1])}, {vex.immediate()});'
    elif op in ('vpshufhw', 'vpshuflw'):
        high = int(op == 'vpshufhw')
        line = f'fp::shuffle_words<{wide}, {high}>(m, {dst}, {source(args[1])}, {vex.immediate()});'
    elif unary or op in ('vshufps', 'vshufpd'):
        imm = DUPLICATES[op] if op in DUPLICATES else vex.immediate()
        lhs = 0 if unary else vector(args[1])
        rhs = source(args[1 if unary else 2])
        control = f'{wide}, {int(op.endswith("pd"))}, {int(unary)}, {imm}'
        line = f'fp::shuffle<{control}>(m, {dst}, {lhs}, {rhs});'
    else:
        lhs = vector(args[1])
        rhs = source(args[2])
        values = f'm, {dst}, {lhs}, {rhs}'
        if op in ('vperm2i128', 'vperm2f128'):
            require(wide)
            line = f'fp::vperm2i128({values}, {vex.immediate()});'
        elif op in ('vpermps', 'vpermd'):
            require(wide)
            line = f'fp::vpermd({values});'
        elif op == 'vpalignr':
            line = f'fp::packed_binary<{wide}>({values}, fp::vpalignr<{vex.immediate()}>);'
        elif op in MASKS:
            mask = vector(args[3])
            require(mask == i.bytes[-1] >> 4)
            line = f'fp::blend_mask<{wide}, {MASKS[op]}>({values}, {mask});'
        elif op in BLENDS:
            line = f'fp::blend_imm<{wide}, {BLENDS[op]}>({values}, {vex.immediate()});'
        else:
            if op == 'vmovlhps':
                require(not wide)
            if op in NEON:
                line = f'fp::neon_binary<{wide}, detail::VectorKind::{NEON[op]}>({values});'
            else:
                fn = {'vmovlhps': 'vpunpcklqdq', 'vunpcklpd': 'vpunpcklqdq', 'vunpckhpd': 'vpunpckhqdq',
                      'vpsllvq': 'qword_shift<true>', 'vpsrlvq': 'qword_shift<false>',
                      'vpmuldq': 'multiply_even<true>', 'vpmuludq': 'multiply_even<false>',
                      'vpsubusb': 'psubusb', 'vpmaddubsw': 'pmaddubsw',
                      'vpmulhuw': 'word_product<false, true>',
                      'vpmaddwd': 'word_product<true>', 'vpmulhw': 'word_product<false>'}.get(op, op)
                line = f'fp::packed_binary<{wide}>({values}, fp::{fn});'
    return vex.finish(line)
