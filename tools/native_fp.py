"""Emit checked split-AVX operations for the native ARM64 dispatcher."""
from fex_regions_aot import X86_OP_MEM, X86_OP_REG, require
from native_vex import Vex

PACKED_MATH = {'vaddps': 0x58, 'vmulps': 0x59, 'vsubps': 0x5c, 'vdivps': 0x5e,
               'vaddpd': 0x58, 'vsubpd': 0x5c}
FUSED = {'vfmsub213ss': 0xab, 'vfmsub213sd': 0xab, 'vfmadd231ss': 0xb9,
         'vfmadd213pd': 0xa8, 'vfmadd213ps': 0xa8, 'vfmadd231ps': 0xb8}
SELECT = {'vminsd': (0x5d, 0), 'vminps': (0x5d, 0), 'vminpd': (0x5d, 0), 'vmaxps': (0x5f, 0),
          'vcmpltsd': (0xc2, 1), 'vcmpltps': (0xc2, 1), 'vcmpeqpd': (0xc2, 0),
          'vcmpnltps': (0xc2, 5), 'vcmpnltpd': (0xc2, 5)}
CONVERT = {'vcvtps2pd', 'vcvtpd2ps', 'vcvtdq2ps', 'vcvttps2dq', 'vcvttpd2dq'}
EXTEND = {'vpmovzxbq': (8, 64), 'vpmovzxbd': (8, 32), 'vpmovzxdq': (32, 64), 'vpmovsxdq': (32, 64)}
WIDE = ({op for op in PACKED_MATH | FUSED | SELECT if op.endswith(('ps', 'pd'))} |
        CONVERT | EXTEND.keys() | {'vroundps', 'vroundpd'})


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    vex = Vex(i, operand)
    wide, width, w = vex.wide, vex.width, vex.w
    xmm, gpr, mem, source = vex.vector, vex.gpr, vex.mem, vex.source
    require(not wide or op in WIDE)
    require(not w or op in FUSED or op in ('vfmadd213sd', 'vcvtsi2ss', 'vcvtsi2sd', 'vcvttsd2si', 'vcvttss2si', 'vmovq'))
    if op in FUSED or op in EXTEND or op in ('vfmadd213ss', 'vfnmadd213ss', 'vfmadd213sd'):
        map_id = 2
    elif op in ('vinsertps', 'vroundss', 'vroundsd', 'vroundps', 'vroundpd'):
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
    elif op in PACKED_MATH:
        require(len(args) == 3)
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), source(args[2])
        double = int(op.endswith('pd'))
        opcode = PACKED_MATH[op]
        if not wide and not double and op != 'vdivps':
            # Keep the narrow NEON fast path when precision is already sticky.
            ptr = rhs if rhs == 'p' else f'm.xmm + {16*rhs}'
            statement = f'if (!fp::packed<{opcode}>(m, {dst}, {lhs}, {ptr})) return;'
        else:
            statement = f'if (!fp::packed_math<{wide}, {double}, {opcode}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in FUSED:
        require(len(args) == 3 and (vex.ctrl & 3) == 1 and w == op.endswith('d'))
        size = (8 if w else 4) if op[-2] == 's' else width
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), source(args[2], size)
        word_type = 'uint64_t' if w else 'uint32_t'
        statement = f'if (!fp::fused<{word_type}, {wide}, {FUSED[op]}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in SELECT:
        require(len(args) == 3)
        opcode, predicate = SELECT[op]
        if opcode == 0xc2:
            require(i.bytes[-1] == predicate)
        word_type = 'uint64_t' if op.endswith('d') else 'uint32_t'
        size = 8 if op.endswith('sd') else width
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), source(args[2], size)
        params = f'{word_type}, {wide}, {size}, {opcode}, {predicate}'
        statement = f'if (!fp::select_vector<{params}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in CONVERT and (op != 'vcvtdq2ps' or wide):
        vex.reserved()
        require(len(args) == 2)
        dst = xmm(args[0], 16 if op in ('vcvtpd2ps', 'vcvttpd2dq') else width)
        rhs = source(args[1], width // 2 if op == 'vcvtps2pd' else width)
        statement = f'if (!fp::convert_vector<fp::Conversion::{op[1:]}, {wide}>(m, {dst}, {rhs})) return;'
    elif op in ('vroundps', 'vroundpd'):
        vex.reserved()
        require(len(args) == 3)
        word_type = 'uint64_t' if op.endswith('d') else 'uint32_t'
        dst, rhs = xmm(args[0]), source(args[1])
        statement = f'if (!fp::round_vector<{word_type}, {wide}, {vex.immediate() & 15}>(m, {dst}, {rhs})) return;'
    elif op in EXTEND:
        vex.reserved()
        require(len(args) == 2)
        small, large = EXTEND[op]
        dst, rhs = xmm(args[0]), source(args[1], width * small // large)
        sign = '' if op == 'vpmovsxdq' else 'u'
        statement = f'fp::extend<{sign}int{small}_t, {sign}int{large}_t, {wide}>(m, {dst}, {rhs});'
    elif op == 'vmovq':
        vex.reserved()
        require(len(args) == 2)
        a, b = args
        opcode = vex.opcode
        # The checked vector path handles GPR transfers and ordinary
        # memory operands. SIB forms and XMM copies can be delegated.
        require((i.modrm >> 6) == 3 or ((i.modrm & 7) != 4 and (not vex.vex3 or i.bytes[1] & 64)))
        if w:
            require((vex.ctrl & 3) == 1 and opcode in (0x6e, 0x7e))
        else:
            require(((vex.ctrl & 3), opcode) in ((2, 0x7e), (1, 0xd6)))
            require(a.type == X86_OP_MEM or b.type == X86_OP_MEM)
        if a.size == 16:
            statement = f'fp::load_qword(m, {xmm(a)}, {qword(b, True)});'
        elif a.type == X86_OP_MEM:
            statement = f'if (!m.write({mem(a, 8)}, 8, {qword(b)})) return;'
        else:
            require(a.type == X86_OP_REG and a.size == 8)
            statement = f'{gpr(a.reg)} = {qword(b)};'
    elif op == 'vmovddup':
        # Snapshot the single source qword before publishing the VEX result.
        vex.reserved()
        require(len(args) == 2 and not vex.vex3 and args[1].type == X86_OP_MEM)
        statement = f'fp::duplicate_qword(m, {xmm(args[0])}, {qword(args[1])});'
    elif op in ('vcvtps2dq', 'vcvtdq2ps'):
        vex.reserved()
        require(len(args) == 2)
        convert = int(op == 'vcvtps2dq')
        statement = f'if (!fp::convert_ps<{convert}>(m, {xmm(args[0])}, {xmm(args[1])})) return;'
    elif op in ('vaddss', 'vsubss', 'vmulss', 'vdivss', 'vfmadd213ss', 'vfnmadd213ss'):
        require(len(args) == 3)
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), word(args[2])
        opcode = {'vaddss': 0x58, 'vsubss': 0x5c, 'vmulss': 0x59,
                  'vdivss': 0x5e, 'vfmadd213ss': 0xa9, 'vfnmadd213ss': 0xad}[op]
        # Preserve the legacy mode while retaining the scoped VEX merge source.
        legacy = op == 'vdivss' and (vex.vex3 or args[2].type == X86_OP_MEM or dst == lhs)
        if legacy:
            statement = f'if (!fp::legacy_div(m, {dst}, {rhs}, {lhs})) return;'
        else:
            statement = f'if (!fp::binary<{opcode}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op == 'vsqrtss':
        require(len(args) == 3)
        xmm(args[1])  # Unused legacy merge input.
        statement = f'if (!fp::root(m, {xmm(args[0])}, {word(args[2])})) return;'
    elif op in ('vucomiss', 'vucomisd'):
        vex.reserved()
        require(len(args) == 2)
        fetch = word if op == 'vucomiss' else qword
        statement = f'if (!fp::compare(m, {fetch(args[0])}, {fetch(args[1])})) return;'
    elif op in ('vaddsd', 'vmulsd', 'vsubsd', 'vdivsd'):
        require(len(args) == 3)
        opcode = {'vaddsd': 0x58, 'vmulsd': 0x59, 'vsubsd': 0x5c, 'vdivsd': 0x5e}[op]
        statement = f'if (!fp::scalar_sd<{opcode}>(m, {xmm(args[0])}, {xmm(args[1])}, {qword(args[2])})) return;'
    elif op == 'vfmadd213sd':
        require(len(args) == 3 and w)
        statement = f'if (!fp::fma_sd(m, {xmm(args[0])}, {xmm(args[1])}, {qword(args[2])})) return;'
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
    elif op == 'vcvttsd2si':
        vex.reserved()
        bits = 64 if w else 32
        require(len(args) == 2 and args[0].type == X86_OP_REG and args[0].size == bits//8)
        statement = f'if (!fp::truncate_sd<int{bits}_t>(m, {gpr(args[0].reg)}, {qword(args[1])})) return;'
    elif op in ('vroundss', 'vroundsd'):
        # The delegated memory form reads a full 16 bytes. Avoid binding a
        # scalar-sized RAM proof to a wider access.
        require(len(args) == 4 and args[2].type == X86_OP_REG)
        xmm(args[1])
        immediate = vex.immediate()
        mode = 0 if immediate & 4 else immediate & 3
        ty, src = ('float', word) if op == 'vroundss' else ('double', qword)
        value = f'std::bit_cast<{ty}>({src(args[2])})'
        statement = f'if (!fp::rounded<{mode}>(m, {xmm(args[0])}, {value})) return;'
    elif op in ('vminss', 'vmaxss', 'vcmpltss', 'vcmpless'):
        require(len(args) == 3)
        lhs = xmm(args[1])
        if op in ('vcmpltss', 'vcmpless'):
            require(i.bytes[-1] == (2 if op == 'vcmpless' else 1))
        opcode = {'vminss': 0x5d, 'vmaxss': 0x5f}.get(op, 0xc2)
        inclusive = int(op == 'vcmpless')
        statement = f'if (!fp::select_ss<{opcode}, {inclusive}>(m, {xmm(args[0])}, {word(args[2])}, {lhs})) return;'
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
        require(op == 'vmovd' and len(args) == 2)
        vex.reserved()
        a, b = args
        if a.size == 16:
            statement = f'fp::load_dword(m, {xmm(a)}, {word(b, True)});'
        elif a.type == X86_OP_MEM:
            statement = f'if (!m.write({mem(a)}, 4, {word(b)})) return;'
        else:
            require(a.type == X86_OP_REG and a.size == 4)
            statement = f'{gpr(a.reg)} = {word(b)};'
    return vex.finish(statement)
