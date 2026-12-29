"""Lower VEX moves, broadcasts and lane transfers over the split guest banks."""
from fex_regions_aot import X86_OP_MEM, X86_OP_REG, require
from native_vex import Vex

# Mandatory prefix, load opcode, store opcode. Low-half loads have a third
# operand that supplies the rest of the register. Only take their stores.
MOVES = {
    'vmovaps': (0, 0x28, 0x29), 'vmovapd': (1, 0x28, 0x29),
    'vmovups': (0, 0x10, 0x11), 'vmovupd': (1, 0x10, 0x11),
    'vmovdqa': (1, 0x6f, 0x7f), 'vmovdqu': (2, 0x6f, 0x7f),
    'vmovss': (2, 0x10, 0x11), 'vmovsd': (3, 0x10, 0x11),
    'vmovlps': (0, None, 0x13), 'vmovlpd': (1, None, 0x13),
}
SCALAR = {'vmovss': 4, 'vmovsd': 8, 'vmovlps': 8, 'vmovlpd': 8}
BROADCAST = {'vpbroadcastb': (0x78, 1), 'vpbroadcastd': (0x58, 4), 'vpbroadcastq': (0x59, 8),
             'vbroadcastss': (0x18, 4), 'vbroadcastsd': (0x19, 8)}
EXTRACT = {'vpextrb': (0x14, 1), 'vpextrd': (0x16, 4), 'vpextrq': (0x16, 8), 'vextractps': (0x17, 4)}
INSERT = {'vpinsrb': (0x20, 1), 'vpinsrw': (0xc4, 2), 'vpinsrd': (0x22, 4)}
HALF = {'vextractf128': 0x19, 'vextracti128': 0x39, 'vinsertf128': 0x18, 'vinserti128': 0x38}
OPS = MOVES.keys() | BROADCAST.keys() | EXTRACT.keys() | INSERT.keys() | HALF.keys() | {'vaesimc'}


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    vex = Vex(i, operand)
    vector, gpr, mem = vex.vector, vex.gpr, vex.mem
    table, opcode, wide = vex.table, vex.opcode, vex.wide

    def scalar(a, size, broadcast=False):
        if a.type == X86_OP_MEM:
            vex.body.append(f'uint64_t v; if (!m.read({mem(a, size)}, {size}, v)) return;')
            return 'v'
        if broadcast:
            return f'fp::lane<{size}>(m, {vector(a, 16)}, 0)'
        require(a.type == X86_OP_REG and a.size == 4)
        return gpr(a.reg)

    if op not in INSERT and op not in ('vinsertf128', 'vinserti128'):
        vex.reserved()
    if op not in MOVES:
        require((vex.ctrl & 3) == 1 and vex.w == (op == 'vpextrq'))
    if op in MOVES:
        pp, load, store = MOVES[op]
        require(table == 1 and (vex.ctrl & 3) == pp and opcode in (load, store) and len(args) == 2)
        dst, src = args
        if op in SCALAR:
            require(not wide and (load or not vex.w))
            size = SCALAR[op]
            if opcode == store:
                line = f'if (!m.store_vec<{size}>({mem(dst, size)}, {vector(src)})) return;'
            else:
                line = f'if (!m.load_vec<{size}>({mem(src, size)}, {vector(dst)})) return;'
        elif dst.type == X86_OP_MEM or src.type == X86_OP_MEM:
            write = dst.type == X86_OP_MEM
            data, reg = (dst, src) if write else (src, dst)
            aligned = int(op in ('vmovaps', 'vmovapd', 'vmovdqa'))
            line = (f'if (!fp::transfer<{wide}, {int(write)}, {aligned}>'
                    f'(m, {mem(data, vex.width)}, {vector(reg)})) return;')
        else:
            line = f'fp::copy<{wide}>(m, {vector(dst)}, {vector(src)});'
    elif op in BROADCAST:
        code, size = BROADCAST[op]
        require(table == 2 and opcode == code and len(args) == 2 and (wide or op != 'vbroadcastsd'))
        line = f'fp::broadcast<{size}, {wide}>(m, {vector(args[0])}, {scalar(args[1], size, True)});'
    elif op == 'vaesimc':
        require(table == 2 and opcode == 0xdb and not wide and len(args) == 2)
        line = f'if (!fp::vaesimc(m, {vector(args[0])}, {vector(args[1])})) return;'
    else:
        imm = vex.immediate()
        if op in EXTRACT:
            code, size = EXTRACT[op]
            require(table == 3 and opcode == code and not wide and len(args) == 3)
            dst, src, _ = args
            value = f'fp::lane<{size}>(m, {vector(src)}, {imm & (16//size-1)})'
            if dst.type == X86_OP_MEM:
                line = f'if (!m.write({mem(dst, size)}, {size}, {value})) return;'
            else:
                require(dst.type == X86_OP_REG and dst.size == max(size, 4))
                line = f'{gpr(dst.reg)} = {value};'
        elif op in INSERT:
            code, size = INSERT[op]
            require(table == (1 if size == 2 else 3) and opcode == code and not wide and len(args) == 4)
            dst, lhs, src, _ = args
            line = (f'fp::insert_lane<{size}>(m, {vector(dst)}, {vector(lhs)}, '
                    f'{scalar(src, size)}, {imm & (16//size-1)});')
        else:
            require(op in HALF and table == 3 and opcode == HALF[op] and wide)
            if opcode & 1:
                require(len(args) == 3)
                line = f'fp::vextracti128<{imm & 1}>(m, {vector(args[0], 16)}, {vector(args[1])});'
            else:
                require(len(args) == 4)
                line = (f'fp::insert_half<{imm & 1}>(m, {vector(args[0])}, '
                        f'{vector(args[1])}, {vector(args[2], 16)});')
    return vex.finish(line)
