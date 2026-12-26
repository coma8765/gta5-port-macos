"""Generate checked VEX integer and bitwise operations over split AVX banks."""
from fex_regions_aot import REG, X86_OP_IMM, X86_OP_MEM, X86_OP_REG, literal, require

# Opcode map, mandatory prefix, opcode. Narrow VANDNPS is SSE-delegated.
OPS = {
    'vpand': (1, 1, 0xdb), 'vpxor': (1, 1, 0xef), 'vandnps': (1, 0, 0x55),
    'vpbroadcastd': (2, 1, 0x58), 'vpinsrd': (3, 1, 0x22),
}


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    require(op in OPS and i.bytes[0] in (0xc4, 0xc5) and i.addr_size == 8 and not any(i.prefix))
    vex3 = i.bytes[0] == 0xc4
    ctrl = i.bytes[2 if vex3 else 1]
    wide = int(bool(ctrl & 4))
    require((i.bytes[1] & 31 if vex3 else 1, ctrl & 3, i.bytes[3 if vex3 else 2]) == OPS[op])
    require(not vex3 or not (ctrl & 128))
    legacy = op == 'vandnps' and not wide
    require(len(args) == {'vpbroadcastd': 2, 'vpinsrd': 4}.get(op, 3))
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

    # Snapshot inputs before publication. Like the pinned SSE path in
    # fex/logicqueue.patch, XMM VANDNPS reads old dst and preserves YMMH.
    # All other narrow forms clear YMMH even on an in-place update.
    dst = vector(args[0])
    body = [f'uint32_t lanes[{width // 4}];', 'auto* bytes = reinterpret_cast<uint8_t*>(lanes);']
    if op != 'vpbroadcastd':
        lhs = vector(args[1])
        body.append(f'fp::store<{wide}>(m, bytes, {dst if legacy else lhs});')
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
            require((ctrl & 0x78) == 0x78)
            body.append(f'for (auto& lane : lanes) lane = {word};')
        else:
            require(not wide and args[3].type == X86_OP_IMM)
            body.append(f'lanes[{args[3].imm & 3}] = {word};')
    else:
        rhs = args[2]
        body.append(f'uint32_t right[{width // 4}];')
        if rhs.type == X86_OP_MEM:
            body.append(f'auto* p = m.ram<false>({mem(rhs, width)}, {width}); if (!p) return;')
            body.append('std::memcpy(right, p, sizeof(right));')
        else:
            body.append(f'fp::store<{wide}>(m, reinterpret_cast<uint8_t*>(right), {vector(rhs)});')
        expr = {'vpand': 'lanes[k] &', 'vpxor': 'lanes[k] ^', 'vandnps': '~lanes[k] &'}[op]
        body.append(f'for (unsigned k = 0; k < {width // 4}; ++k) lanes[k] = {expr} right[k];')
    body.append(f'fp::load<{wide}, {int(not legacy)}>(m, {dst}, bytes);')
    return body, [end], None
