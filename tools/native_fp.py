"""Emit checked split-AVX operations for the native ARM64 dispatcher."""
from fex_regions_aot import REG, X86_OP_IMM, X86_OP_MEM, X86_OP_REG, literal, require


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    require(i.bytes[0] in (0xc4, 0xc5) and i.addr_size == 8 and not any(i.prefix))
    vex3 = i.bytes[0] == 0xc4
    ctrl = i.bytes[2 if vex3 else 1]
    wide = bool(ctrl & 4)
    require(not wide or op in ('vmovups', 'vmovdqu', 'vmovupd', 'vbroadcastss'))
    w = vex3 and bool(ctrl & 128)
    require(not w or op in ('vfmadd213sd', 'vcvtsi2ss', 'vcvtsi2sd', 'vcvttsd2si', 'vcvttss2si', 'vmovq'))
    if vex3:
        map_id = {'vbroadcastss': 2, 'vfmadd213ss': 2, 'vfnmadd213ss': 2, 'vfmadd213sd': 2,
                  'vinsertps': 3, 'vroundss': 3, 'vroundsd': 3}.get(op, 1)
        require((i.bytes[1] & 31) == map_id)
        require(i.bytes[1] & 64 or any(a.type == X86_OP_MEM for a in args))
    end = i.address + i.size
    body = []

    def xmm(a):
        require(a.type == X86_OP_REG and a.size == (32 if wide else 16))
        name = i.reg_name(a.reg)
        require(name.startswith('ymm' if wide else 'xmm') and 0 <= int(name[3:]) < 16)
        return int(name[3:])

    def gpr(r):
        name = i.reg_name(r)
        require(name in REG)
        return f'm.r[{REG[name]}]'

    def mem(a, width=4):
        x = a.mem
        require(a.size == width and not x.segment)
        terms = [literal(x.disp)]
        if x.base:
            terms.append(literal(end) if i.reg_name(x.base) == 'rip' else gpr(x.base))
        if x.index:
            terms.append(f'{gpr(x.index)} * {x.scale}')
        return operand or ' + '.join(terms)

    def word(a, scalar=False, lane=0):
        if a.type == X86_OP_MEM:
            body.append(f'uint64_t v; if (!m.read({mem(a)}, 4, v)) return;')
            return 'uint32_t(v)'
        if scalar:
            require(a.type == X86_OP_REG and a.size == 4)
            return f'uint32_t({gpr(a.reg)})'
        return f'fp::word(m, {xmm(a)}, {lane})'

    def qword(a, scalar=False):
        if a.type == X86_OP_MEM:
            body.append(f'uint64_t v; if (!m.read({mem(a, 8)}, 8, v)) return;')
            return 'v'
        if scalar:
            require(a.type == X86_OP_REG and a.size == 8)
            return gpr(a.reg)
        return f'fp::qword(m, {xmm(a)})'

    def reserved():
        require((ctrl & 0x78) == 0x78)

    def vector_mem(a, store=False):
        width = 32 if wide else 16
        body.append(f'auto* p = m.ram<{int(store)}>({mem(a, width)}, {width}); if (!p) return;')
        return 'p'

    if op in ('vsubpd', 'vhaddpd'):
        require(len(args) == 3 and (ctrl & 3) == 1)
        dst, lhs = xmm(args[0]), xmm(args[1])
        horizontal = op == 'vhaddpd'
        if horizontal:
            rhs = f'm.xmm + 16*{xmm(args[2])}'
        else:
            require(args[2].type == X86_OP_MEM)
            rhs = vector_mem(args[2])
        statement = f'if (!fp::double_pair<{int(horizontal)}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op == 'vmovq':
        reserved()
        require(len(args) == 2)
        a, b = args
        opcode = i.bytes[3 if vex3 else 2]
        # The checked vector path handles GPR transfers and ordinary
        # memory operands. SIB forms and XMM copies can be delegated.
        require((i.modrm >> 6) == 3 or ((i.modrm & 7) != 4 and (not vex3 or i.bytes[1] & 64)))
        if w:
            require((ctrl & 3) == 1 and opcode in (0x6e, 0x7e))
        else:
            require(((ctrl & 3), opcode) in ((2, 0x7e), (1, 0xd6)))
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
        reserved()
        require(len(args) == 2 and not vex3 and args[1].type == X86_OP_MEM)
        statement = f'fp::duplicate_qword(m, {xmm(args[0])}, {qword(args[1])});'
    elif op == 'vbroadcastss':
        reserved()
        require(len(args) == 2 and args[1].type == X86_OP_MEM and vex3)
        statement = f'fp::broadcast_ss<{int(wide)}>(m, {xmm(args[0])}, {word(args[1])});'
    elif op in ('vmovdqu', 'vmovups', 'vmovupd'):
        reserved()
        require(len(args) == 2 and (wide or op != 'vmovups'))
        if op == 'vmovupd' and not wide:
            require(args[0].type == X86_OP_MEM)
        a, b = args
        if a.type == X86_OP_MEM:
            vector_mem(a, True)
            statement = f'fp::store<{int(wide)}>(m, p, {xmm(b)});'
        elif b.type == X86_OP_MEM:
            vector_mem(b)
            statement = f'fp::load<{int(wide)}>(m, {xmm(a)}, p);'
        else:
            statement = f'fp::copy<{int(wide)}>(m, {xmm(a)}, {xmm(b)});'
    elif op in ('vaddps', 'vsubps', 'vmulps'):
        require(len(args) == 3)
        dst, lhs = xmm(args[0]), xmm(args[1])
        rhs = vector_mem(args[2]) if args[2].type == X86_OP_MEM else f'm.xmm + {16*xmm(args[2])}'
        opcode = {'vaddps': 0x58, 'vsubps': 0x5c, 'vmulps': 0x59}[op]
        statement = f'if (!fp::packed<{opcode}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op in ('vcvtps2dq', 'vcvtdq2ps'):
        reserved()
        require(len(args) == 2)
        convert = int(op == 'vcvtps2dq')
        statement = f'if (!fp::convert_ps<{convert}>(m, {xmm(args[0])}, {xmm(args[1])})) return;'
    elif op in ('vaddss', 'vsubss', 'vmulss', 'vdivss', 'vfmadd213ss', 'vfnmadd213ss'):
        require(len(args) == 3)
        dst, lhs, rhs = xmm(args[0]), xmm(args[1]), word(args[2])
        opcode = {'vaddss': 0x58, 'vsubss': 0x5c, 'vmulss': 0x59,
                  'vdivss': 0x5e, 'vfmadd213ss': 0xa9, 'vfnmadd213ss': 0xad}[op]
        # Preserve the legacy mode while retaining the scoped VEX merge source.
        legacy = op == 'vdivss' and (vex3 or args[2].type == X86_OP_MEM or dst == lhs)
        if legacy:
            statement = f'if (!fp::legacy_div(m, {dst}, {rhs}, {lhs})) return;'
        else:
            statement = f'if (!fp::binary<{opcode}>(m, {dst}, {lhs}, {rhs})) return;'
    elif op == 'vsqrtss':
        require(len(args) == 3)
        xmm(args[1])  # Unused legacy merge input.
        statement = f'if (!fp::root(m, {xmm(args[0])}, {word(args[2])})) return;'
    elif op == 'vucomiss':
        reserved()
        require(len(args) == 2)
        statement = f'if (!fp::compare(m, {word(args[0])}, {word(args[1])})) return;'
    elif op == 'vmulsd':
        require(len(args) == 3)
        statement = f'if (!fp::multiply_sd(m, {xmm(args[0])}, {xmm(args[1])}, {qword(args[2])})) return;'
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
        reserved()
        bits = 64 if w else 32
        require(len(args) == 2 and args[0].type == X86_OP_REG and args[0].size == bits//8)
        statement = f'if (!fp::truncate_sd<int{bits}_t>(m, {gpr(args[0].reg)}, {qword(args[1])})) return;'
    elif op in ('vroundss', 'vroundsd'):
        # The delegated memory form reads a full 16 bytes. Avoid binding a
        # scalar-sized RAM proof to a wider access.
        require(len(args) == 4 and args[2].type == X86_OP_REG and args[3].type == X86_OP_IMM)
        xmm(args[1])
        mode = 0 if args[3].imm & 4 else args[3].imm & 3
        ty, src = ('float', word) if op == 'vroundss' else ('double', qword)
        value = f'std::bit_cast<{ty}>({src(args[2])})'
        statement = f'if (!fp::rounded<{mode}>(m, {xmm(args[0])}, {value})) return;'
    elif op in ('vminss', 'vmaxss', 'vcmpltss', 'vcmpless'):
        require(len(args) == 3)
        lhs = xmm(args[1])
        if op in ('vcmpltss', 'vcmpless'):
            require(args[2].type == X86_OP_REG and i.bytes[-1] == (2 if op == 'vcmpless' else 1))
        opcode = {'vminss': 0x5d, 'vmaxss': 0x5f}.get(op, 0xc2)
        inclusive = int(op == 'vcmpless')
        statement = f'if (!fp::select_ss<{opcode}, {inclusive}>(m, {xmm(args[0])}, {word(args[2])}, {lhs})) return;'
    elif op == 'vcvttss2si':
        reserved()
        require(len(args) == 2 and args[0].type == X86_OP_REG and args[0].size == (8 if w else 4))
        fn = 'truncate_i64' if w else 'truncate'
        statement = f'if (!fp::{fn}(m, {gpr(args[0].reg)}, {word(args[1])})) return;'
    elif op in ('vxorps', 'vxorpd'):
        require(len(args) == 3)
        statement = f'fp::xor_ps(m, {xmm(args[0])}, {xmm(args[1])}, {xmm(args[2])});'
    elif op == 'vinsertps':
        require(len(args) == 4 and args[3].type == X86_OP_IMM)
        sel = args[3].imm & 255
        rhs = word(args[2], lane=sel >> 6)
        statement = f'fp::insert(m, {xmm(args[0])}, {xmm(args[1])}, {rhs}, {sel});'
    else:
        require(op == 'vmovd' and len(args) == 2)
        reserved()
        a, b = args
        if a.size == 16:
            statement = f'fp::load_dword(m, {xmm(a)}, {word(b, True)});'
        elif a.type == X86_OP_MEM:
            statement = f'if (!m.write({mem(a)}, 4, {word(b)})) return;'
        else:
            require(a.type == X86_OP_REG and a.size == 4)
            statement = f'{gpr(a.reg)} = {word(b)};'
    return [*body, statement], [end], None
