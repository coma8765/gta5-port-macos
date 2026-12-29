"""Generate checked VEX integer and bitwise operations over split AVX banks."""
from fex_regions_aot import REG, X86_OP_IMM, X86_OP_MEM, X86_OP_REG, literal, require

# Opcode map, mandatory prefix, opcode.
OPS = {
    'vpextrb': (3, 1, 0x14), 'vpmovmskb': (1, 1, 0xd7),
    'vpmaxuw': (2, 1, 0x3e), 'vpcmpeqw': (1, 1, 0x75),
    'vpackuswb': (1, 1, 0x67), 'vpaddq': (1, 1, 0xd4),
    'vpand': (1, 1, 0xdb), 'vpxor': (1, 1, 0xef), 'vandnps': (1, 0, 0x55),
    'vpcmpeqd': (1, 1, 0x76), 'vpsubd': (1, 1, 0xfa), 'vpor': (1, 1, 0xeb),
    'vpaddb': (1, 1, 0xfc), 'vpaddd': (1, 1, 0xfe),
    'vpermq': (3, 1, 0x00), 'vpminud': (2, 1, 0x3b),
    'vpmovsxbd': (2, 1, 0x21), 'vpmovsxbw': (2, 1, 0x20),
    'vpackssdw': (1, 1, 0x6b), 'vpacksswb': (1, 1, 0x63), 'vpsllw': (1, 1, 0x71),
    'vpcmpgtb': (1, 1, 0x64), 'vpunpckldq': (1, 1, 0x62),
    'vpbroadcastq': (2, 1, 0x59), 'vextracti128': (3, 1, 0x39),
    'vpshufd': (1, 1, 0x70), 'vpextrd': (3, 1, 0x16),
    'vshufps': (1, 0, 0xc6), 'vblendvps': (3, 1, 0x4a),
    'vpbroadcastd': (2, 1, 0x58), 'vpinsrd': (3, 1, 0x22),
    'vaesdec': (2, 1, 0xde), 'vaesdeclast': (2, 1, 0xdf),
}


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    require(op in OPS and i.bytes[0] in (0xc4, 0xc5) and i.addr_size == 8 and not any(i.prefix))
    vex3 = i.bytes[0] == 0xc4
    ctrl = i.bytes[2 if vex3 else 1]
    wide = int(bool(ctrl & 4))
    require((i.bytes[1] & 31 if vex3 else 1, ctrl & 3, i.bytes[3 if vex3 else 2]) == OPS[op])
    require(not vex3 or bool(ctrl & 128) == (op == 'vpermq'))
    if op in ('vpmovmskb', 'vpbroadcastd', 'vpbroadcastq', 'vpmovsxbd', 'vpmovsxbw'):
        require(len(args) == 2 and (ctrl & 0x78) == 0x78)
    else:
        require(len(args) == (4 if op in ('vpinsrd', 'vshufps', 'vblendvps') else 3))
    require(not vex3 or i.bytes[1] & 64 or any(a.type == X86_OP_MEM for a in args))
    end = i.address + i.size
    width = 32 if wide else 16

    def vector(a, size=width):
        require(a.type == X86_OP_REG and a.size == size)
        name = i.reg_name(a.reg)
        require(name.startswith('ymm' if size == 32 else 'xmm') and 0 <= int(name[3:]) < 16)
        return int(name[3:])

    def gpr(r):
        name = i.reg_name(r)
        require(name in REG)
        return f'm.r[{REG[name]}]'

    def mem(a, size):
        x = a.mem
        require(a.size == size and not x.segment)
        terms = [literal(x.disp)]
        if x.base:
            terms.append(literal(end) if i.reg_name(x.base) == 'rip' else gpr(x.base))
        if x.index:
            terms.append(f'{gpr(x.index)} * {x.scale}')
        return operand or ' + '.join(terms)

    if op in ('vpermq', 'vpsllw', 'vextracti128'):
        require((wide or op == 'vpsllw') and args[2].type == X86_OP_IMM)
        # Only VPSLLW uses VEX.vvvv as a destination.
        require(op == 'vpsllw' or (ctrl & 0x78) == 0x78)
        extract = op == 'vextracti128'
        dst, src = vector(args[0], 16 if extract else width), vector(args[1])
        imm = args[2].imm & (1 if extract else 255)
        if op == 'vpsllw' and not wide:
            return [f'fp::vpsllw<{imm}, false>(m, {dst}, {src});'], [end], None
        return [f'fp::{op}<{imm}>(m, {dst}, {src});'], [end], None

    if op in ('vpmovsxbd', 'vpmovsxbw'):
        require(wide)
        dst, src = vector(args[0]), args[1]
        size = 8 if op == 'vpmovsxbd' else 16
        if src.type == X86_OP_MEM:
            body = [f'auto* p = m.ram<false>({mem(src, size)}, {size}); if (!p) return;']
        else:
            require(size == 8)
            body = [f'auto* p = m.xmm + 16 * {vector(src, 16)};']
        return body + [f'fp::{op}(m, {dst}, p);'], [end], None

    if op in ('vpcmpgtb', 'vpunpckldq', 'vpaddq'):
        require(not wide)
        if args[2].type == X86_OP_REG:
            require(op == 'vpcmpgtb')
            dst, lhs, rhs = map(vector, args)
            return [f'fp::{op}(m, {dst}, {lhs}, m.xmm + 16*{rhs});'], [end], None
        require(args[2].type == X86_OP_MEM)
        dst, lhs = vector(args[0]), vector(args[1])
        return [f'auto* p = m.ram<false>({mem(args[2], 16)}, 16); if (!p) return;',
                f'fp::{op}(m, {dst}, {lhs}, p);'], [end], None

    if op == 'vpbroadcastq':
        require(not wide)
        dst, src = map(vector, args)
        return [f'fp::vpbroadcastq(m, {dst}, {src});'], [end], None

    if op in ('vpminud', 'vpackssdw', 'vpacksswb', 'vpackuswb', 'vpmaxuw', 'vpcmpeqw'):
        require(op != 'vpackuswb' if wide else op not in ('vpminud', 'vpackssdw'))
        dst, lhs, rhs = map(vector, args)
        bank = 'ymm' if wide else 'xmm'
        return [f'fp::binary_{bank}(m, {dst}, {lhs}, {rhs}, fp::{op});'], [end], None

    if op in ('vpaddb', 'vpaddd'):
        require(wide)
        dst, lhs, rhs = map(vector, args)
        lane = 'uint8_t' if op == 'vpaddb' else 'uint32_t'
        return [f'fp::vpadd<{lane}>(m, {dst}, {lhs}, {rhs});'], [end], None

    if op in ('vaesdec', 'vaesdeclast'):
        # The checked XMM helper reads old dst. Accept only VEX forms
        # where that agrees with the explicitly encoded first source.
        require(not wide and i.size == 5 and i.bytes[4] >= 0xc0)
        dst, lhs, rhs = map(vector, args)
        require(dst == lhs)
        last = int(op == 'vaesdeclast')
        return [f'if (!fp::vaesdec<{last}>(m, {dst}, {rhs})) return;'], [end], None

    if op == 'vpmovmskb':
        dst, src = args
        require(not wide and dst.type == X86_OP_REG and dst.size == 4)
        return [f'{gpr(dst.reg)} = fp::vpmovmskb(m, {vector(src)});'], [end], None

    if op in ('vpextrb', 'vpextrd'):
        # The reference corrects only register destinations. A dword
        # register write clears its high half and leaves both AVX banks.
        dst, src, selector = args
        require(not wide and (ctrl & 0x78) == 0x78 and selector.type == X86_OP_IMM)
        require(dst.type == X86_OP_REG and dst.size == 4)
        word = (f'm.xmm[16*{vector(src)} + {selector.imm & 15}]' if op == 'vpextrb'
                else f'fp::word(m, {vector(src)}, {selector.imm & 3})')
        return [f'{gpr(dst.reg)} = {word};'], [end], None

    # Snapshot both VEX inputs before publication, including on aliases.
    dst = vector(args[0])
    body = [f'uint32_t lanes[{width // 4}];', 'auto* bytes = reinterpret_cast<uint8_t*>(lanes);']
    if op not in ('vpbroadcastd', 'vpshufd'):
        lhs = vector(args[1])
        body.append(f'fp::store<{wide}>(m, bytes, {lhs});')
    if op in ('vpbroadcastd', 'vpinsrd'):
        broadcast = op == 'vpbroadcastd'
        src = args[1 if broadcast else 2]
        if src.type == X86_OP_MEM:
            body.append(f'uint64_t v; if (!m.read({mem(src, 4)}, 4, v)) return;')
            word = 'uint32_t(v)'
        elif broadcast:
            word = f'fp::word(m, {vector(src, 16)})'
        else:
            require(src.type == X86_OP_REG and src.size == 4)
            word = f'uint32_t({gpr(src.reg)})'
        if broadcast:
            body.append(f'for (auto& lane : lanes) lane = {word};')
        else:
            require(not wide and args[3].type == X86_OP_IMM)
            body.append(f'lanes[{args[3].imm & 3}] = {word};')
    else:
        rhs = args[1 if op == 'vpshufd' else 2]
        # Avoid delegated encodings outside the reference correction set.
        if op == 'vpcmpeqd' or (not wide and op in ('vpsubd', 'vpshufd')):
            require(rhs.type == X86_OP_REG)
        body.append(f'uint32_t right[{width // 4}];')
        if rhs.type == X86_OP_MEM:
            body.append(f'auto* p = m.ram<false>({mem(rhs, width)}, {width}); if (!p) return;')
            body.append('std::memcpy(right, p, sizeof(right));')
        else:
            body.append(f'fp::store<{wide}>(m, reinterpret_cast<uint8_t*>(right), {vector(rhs)});')
        if op in ('vpshufd', 'vshufps'):
            require(args[-1].type == X86_OP_IMM)
            if op == 'vpshufd':
                require((ctrl & 0x78) == 0x78)
            # Both instructions restart the same four selectors in each
            # 128-bit half. SHUFPS takes its first pair from the left.
            picks = []
            for k in range(4):
                source = 'lanes' if op == 'vshufps' and k < 2 else 'right'
                picks.append(f'{source}[base + {(args[-1].imm >> (2*k)) & 3}]')
            body.append(f'for (unsigned base = 0; base < {width // 4}; base += 4) {{')
            body.append('    const uint32_t tmp[] = {' + ', '.join(picks) + '};')
            body.append('    std::memcpy(lanes + base, tmp, sizeof(tmp));')
            body.append('}')
        else:
            if op == 'vblendvps':
                # Read the entire RHS even for a mask of all zeroes. The
                # mask register can alias either source or the destination.
                mask = vector(args[3])
                require(mask == i.bytes[-1] >> 4)
                body.append(f'uint32_t select[{width // 4}];')
                body.append(f'fp::store<{wide}>(m, reinterpret_cast<uint8_t*>(select), {mask});')
            expr = {
                'vpand': 'lanes[k] & right[k]', 'vpxor': 'lanes[k] ^ right[k]',
                'vandnps': '~lanes[k] & right[k]', 'vpor': 'lanes[k] | right[k]',
                'vpcmpeqd': 'lanes[k] == right[k] ? UINT32_MAX : 0u',
                'vpsubd': 'lanes[k] - right[k]',
                'vblendvps': 'select[k] >> 31 ? right[k] : lanes[k]',
            }[op]
            body.append(f'for (unsigned k = 0; k < {width // 4}; ++k) lanes[k] = {expr};')
    body.append(f'fp::load<{wide}>(m, {dst}, bytes);')
    return body, [end], None
