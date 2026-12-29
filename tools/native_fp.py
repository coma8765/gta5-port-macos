"""Emit checked split-AVX operations for the native ARM64 dispatcher."""
from fex_regions_aot import Unsupported, X86_OP_MEM, X86_OP_REG, require
from native_vex import Vex

PACKED_MATH = {'vaddps': 0x58, 'vmulps': 0x59, 'vsubps': 0x5c, 'vdivps': 0x5e,
               'vaddpd': 0x58, 'vmulpd': 0x59, 'vsubpd': 0x5c, 'vdivpd': 0x5e,
               'vaddsubps': 0xd0, 'vaddsubpd': 0xd0, 'vhaddps': 0x7c, 'vhsubps': 0x7d}
# FMA3 encodes the permutation in the high nibble, signs in bits 2:1,
# scalar in bit 0 and precision in VEX.W.
FUSED = {
    f'vf{operation}{order}{suffix}': base | signs | int(suffix.startswith('s'))
    for order, base in ((132, 0x98), (213, 0xa8), (231, 0xb8))
    for operation, signs in (('madd', 0), ('msub', 2), ('nmadd', 4), ('nmsub', 6))
    for suffix in ('ps', 'pd', 'ss', 'sd')
} | {
    # 96/97, A6/A7 and B6/B7 are always packed. Bit 0 selects parity.
    f'vf{operation}{order}{suffix}': base + parity
    for order, base in ((132, 0x96), (213, 0xa6), (231, 0xb6))
    for parity, operation in enumerate(('maddsub', 'msubadd'))
    for suffix in ('ps', 'pd')
}
CONVERT = {'vcvtps2pd', 'vcvtpd2ps', 'vcvtdq2ps', 'vcvtdq2pd', 'vcvttps2dq', 'vcvttpd2dq'}
WIDE = ({op for op in PACKED_MATH | FUSED if op.endswith(('ps', 'pd'))} |
        CONVERT | {'vroundps', 'vroundpd', 'vsqrtps', 'vrcpps', 'vrsqrtps', 'vcvtph2ps', 'vcvtps2ph'})


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    vex = Vex(i, operand)
    wide, width, w = vex.wide, vex.width, vex.w
    xmm, gpr, mem, source = vex.vector, vex.gpr, vex.mem, vex.source
    pp = vex.ctrl & 3
    select = vex.table == 1 and vex.opcode in (0x5d, 0x5f, 0xc2)
    require(not wide or op in WIDE or (select and pp < 2))
    require(not w or op in FUSED or op in ('vcvtsi2ss', 'vcvtsi2sd', 'vcvttsd2si', 'vcvttss2si'))
    if op in FUSED or op == 'vcvtph2ps':
        map_id = 2
    elif op in ('vinsertps', 'vroundss', 'vroundsd', 'vroundps', 'vroundpd', 'vdpps', 'vcvtps2ph'):
        map_id = 3
    else:
        map_id = 1
    require(vex.table == map_id)

    def word(a, scalar=False, lane=0):
        if a.type == X86_OP_MEM:
            vex.body.append(f'uint64_t v; if (!m.read({mem(a)}, 4, v)) return;')
            return 'uint32_t(v)'
        if scalar:
            require(a.type == X86_OP_REG and a.size == 4)
            return f'uint32_t({gpr(a.reg)})'
        return f'fp::word(m, {xmm(a)}, {lane})'

    def qword(a, scalar=False):
        if a.type == X86_OP_MEM:
            vex.body.append(f'uint64_t v; if (!m.read({mem(a, 8)}, 8, v)) return;')
            return 'v'
        if scalar:
            require(a.type == X86_OP_REG and a.size == 8)
            return gpr(a.reg)
        return f'fp::qword(m, {xmm(a)})'

    if op == 'vhaddpd':
        require(len(args) == 3 and (vex.ctrl & 3) == 1)
        dst, lhs, rhs = map(xmm, args)
        statement = f'if (!fp::horizontal_pd(m, {dst}, {lhs}, {rhs})) return;'
    elif op == 'vdpps':
        require(len(args) == 4 and (vex.ctrl & 3) == 1 and vex.opcode == 0x40)
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), source(args[2])
        statement = f'if (!fp::dot_ps<{vex.immediate()}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in PACKED_MATH:
        require(len(args) == 3 and vex.opcode == PACKED_MATH[op])
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), source(args[2])
        double = int(op.endswith('pd'))
        opcode = PACKED_MATH[op]
        if not wide and not double and opcode in (0x58, 0x59, 0x5c):
            # Keep the narrow NEON fast path when precision is already sticky.
            ptr = rhs if rhs == 'p' else f'm.xmm + {16*rhs}'
            statement = f'if (!fp::packed<{opcode}>(m, {dst}, {lhs}, {ptr})) return;'
        else:
            statement = f'if (!fp::packed_math<{wide}, {double}, {opcode}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in FUSED:
        require(len(args) == 3 and (vex.ctrl & 3) == 1 and w == op.endswith('d') and vex.opcode == FUSED[op])
        size = (8 if w else 4) if op.endswith(('ss', 'sd')) else width
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), source(args[2], size)
        word_type = 'uint64_t' if w else 'uint32_t'
        statement = f'if (!fp::fused<{word_type}, {wide}, {FUSED[op]}>(m, {dst}, {lhs}, {rhs})) return;'
    elif select:
        # Capstone folds the predicate into the mnemonic for all 32 named
        # forms. The encoding determines precision, lane count and relation.
        require(len(args) == 3)
        opcode = vex.opcode
        predicate = i.bytes[-1] if opcode == 0xc2 else 0
        require(predicate < 32 and i.imm_size == int(opcode == 0xc2))
        dst, lhs = xmm(args[0]), xmm(args[1])
        if pp == 2 and (opcode != 0xc2 or predicate in (1, 2)):
            # These four older forms also support the unscoped SSE path.
            inclusive = int(predicate == 2)
            statement = f'if (!fp::select_ss<{opcode}, {inclusive}>(m, {dst}, {word(args[2])}, {lhs})) return;'
        else:
            word_type = 'uint64_t' if pp & 1 else 'uint32_t'
            size = (width, width, 4, 8)[pp]
            rhs = source(args[2], size)
            params = f'{word_type}, {wide}, {size}, {opcode}, {predicate}'
            statement = f'if (!fp::select_vector<{params}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in CONVERT and (op != 'vcvtdq2ps' or wide):
        vex.reserved()
        require(len(args) == 2)
        dst = xmm(args[0], 16 if op in ('vcvtpd2ps', 'vcvttpd2dq') else width)
        rhs = source(args[1], width // 2 if op in ('vcvtps2pd', 'vcvtdq2pd') else width)
        statement = f'if (!fp::convert_vector<fp::Conversion::{op[1:]}, {wide}>(m, {dst}, {rhs})) return;'
    elif op == 'vcvtph2ps':
        vex.reserved()
        require(len(args) == 2 and (vex.ctrl & 3) == 1 and vex.opcode == 0x13)
        dst, rhs = xmm(args[0]), source(args[1], width // 2)
        statement = f'if (!fp::from_half<{wide}>(m, {dst}, {rhs})) return;'
    elif op == 'vcvtps2ph':
        vex.reserved()
        require(len(args) == 3 and (vex.ctrl & 3) == 1 and vex.opcode == 0x1d)
        dst, src, _ = args
        if dst.type == X86_OP_MEM:
            n = width // 2
            vex.body.append(f'auto* p = m.ram<true>({mem(dst, n)}, {n}); if (!p) return;')
            dest = 'p'
        else:
            dest = xmm(dst, 16)
        statement = f'if (!fp::to_half<{wide}, {vex.immediate() & 7}>(m, {dest}, {xmm(src)})) return;'
    elif op in ('vroundps', 'vroundpd'):
        vex.reserved()
        require(len(args) == 3)
        word_type = 'uint64_t' if op.endswith('d') else 'uint32_t'
        dst, rhs = xmm(args[0]), source(args[1])
        statement = f'if (!fp::round_vector<{word_type}, {wide}, {vex.immediate() & 15}>(m, {dst}, {rhs})) return;'
    elif op in ('vcvtps2dq', 'vcvtdq2ps'):
        vex.reserved()
        require(len(args) == 2)
        convert = int(op == 'vcvtps2dq')
        rhs = xmm(args[1]) if convert else source(args[1])
        statement = f'if (!fp::convert_ps<{convert}>(m, {xmm(args[0])}, {rhs})) return;'
    elif op in ('vaddss', 'vsubss', 'vmulss', 'vdivss'):
        require(len(args) == 3)
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), word(args[2])
        opcode = {'vaddss': 0x58, 'vsubss': 0x5c, 'vmulss': 0x59, 'vdivss': 0x5e}[op]
        # Preserve the legacy mode while retaining the scoped VEX merge source.
        legacy = op == 'vdivss' and (vex.vex3 or args[2].type == X86_OP_MEM or dst == lhs)
        if legacy:
            statement = f'if (!fp::legacy_div(m, {dst}, {rhs}, {lhs})) return;'
        else:
            statement = f'if (!fp::binary<{opcode}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in ('vsqrtps', 'vsqrtpd', 'vsqrtsd', 'vrcpps', 'vrsqrtps', 'vrcpss', 'vrsqrtss'):
        scalar = int(op.endswith(('ss', 'sd')))
        require(len(args) == 2 + scalar)
        if not scalar:
            vex.reserved()
        size = (8 if op == 'vsqrtsd' else 4) if scalar else width
        dst, src = xmm(args[0]), source(args[-1], size)
        merge = xmm(args[1]) if scalar else 0
        if op.startswith('vsqrt'):
            ty = 'uint64_t' if op.endswith('d') else 'uint32_t'
            statement = f'if (!fp::square_root<{ty}, {wide}, {scalar}>(m, {dst}, {src}, {merge})) return;'
        else:
            root = int(op.startswith('vrsqrt'))
            statement = f'fp::estimate<{root}, {scalar}, {wide}>(m, {dst}, {src}, {merge});'
    elif op == 'vsqrtss':
        require(len(args) == 3)
        xmm(args[1])  # Unused legacy merge input.
        statement = f'if (!fp::root(m, {xmm(args[0])}, {word(args[2])})) return;'
    elif op in ('vucomiss', 'vucomisd', 'vcomiss'):
        vex.reserved()
        require(len(args) == 2)
        fetch = qword if op == 'vucomisd' else word
        ordered = ', true' if op == 'vcomiss' else ''
        statement = f'if (!fp::compare(m, {fetch(args[0])}, {fetch(args[1])}{ordered})) return;'
    elif op in ('vaddsd', 'vmulsd', 'vsubsd', 'vdivsd'):
        require(len(args) == 3)
        opcode = {'vaddsd': 0x58, 'vmulsd': 0x59, 'vsubsd': 0x5c, 'vdivsd': 0x5e}[op]
        statement = f'if (!fp::scalar_sd<{opcode}>(m, {xmm(args[0])}, {xmm(args[1])}, {qword(args[2])})) return;'
    elif op == 'vcvtss2sd' and args[2].type == X86_OP_MEM:
        require(len(args) == 3)
        statement = f'if (!fp::widen(m, {xmm(args[0])}, {word(args[2])}, {xmm(args[1])})) return;'
    elif op in ('vcvtss2sd', 'vcvtsd2ss'):
        require(len(args) == 3 and args[2].type == X86_OP_REG)
        xmm(args[1])
        fn, src = ('widen', word) if op == 'vcvtss2sd' else ('narrow', qword)
        statement = f'if (!fp::{fn}(m, {xmm(args[0])}, {src(args[2])})) return;'
    elif op in ('vcvtsi2ss', 'vcvtsi2sd'):
        require(len(args) == 3)
        xmm(args[1])
        ty = 'float' if op == 'vcvtsi2ss' else 'double'
        value = f'int64_t({qword(args[2], True)})' if w else f'int32_t({word(args[2], True)})'
        statement = f'if (!fp::convert_signed<{ty}>(m, {xmm(args[0])}, {value})) return;'
    elif op in ('vcvttsd2si', 'vcvtsd2si'):
        vex.reserved()
        bits = 64 if w else 32
        require(len(args) == 2 and args[0].type == X86_OP_REG and args[0].size == bits//8)
        rounded = int(op == 'vcvtsd2si')
        require(not rounded or (bits == 32 and args[1].type == X86_OP_REG))
        statement = f'if (!fp::truncate_sd<int{bits}_t, {rounded}>(m, {gpr(args[0].reg)}, {qword(args[1])})) return;'
    elif op in ('vroundss', 'vroundsd') and args[2].type == X86_OP_MEM:
        require(len(args) == 4)
        size = 4 if op == 'vroundss' else 8
        params = f'uint{8*size}_t, false, {vex.immediate() & 15}, true'
        statement = f'if (!fp::round_vector<{params}>(m, {xmm(args[0])}, {source(args[2], size)}, {xmm(args[1])})) return;'
    elif op in ('vroundss', 'vroundsd'):
        # Preserve the delegated SSE register contract.
        require(len(args) == 4 and args[2].type == X86_OP_REG)
        xmm(args[1])
        immediate = vex.immediate()
        mode = 0 if immediate & 4 else immediate & 3
        ty, src = ('float', word) if op == 'vroundss' else ('double', qword)
        value = f'std::bit_cast<{ty}>({src(args[2])})'
        statement = f'if (!fp::rounded<{mode}>(m, {xmm(args[0])}, {value})) return;'
    elif op == 'vcvttss2si':
        vex.reserved()
        require(len(args) == 2 and args[0].type == X86_OP_REG and args[0].size == (8 if w else 4))
        fn = 'truncate_i64' if w else 'truncate'
        statement = f'if (!fp::{fn}(m, {gpr(args[0].reg)}, {word(args[1])})) return;'
    elif op == 'vinsertps':
        require(len(args) == 4)
        sel = vex.immediate()
        rhs = word(args[2], lane=sel >> 6)
        statement = f'fp::insert(m, {xmm(args[0])}, {xmm(args[1])}, {rhs}, {sel});'
    else:
        raise Unsupported
    return vex.finish(statement)
