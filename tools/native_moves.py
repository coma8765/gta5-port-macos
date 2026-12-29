"""Lower VEX moves, broadcasts and lane transfers over the split guest banks."""
from fex_regions_aot import X86_OP_MEM, X86_OP_REG, require
from native_vex import Vex

# Mandatory prefix, load opcode, store opcode.
MOVES = {
    'vmovaps': (0, 0x28, 0x29), 'vmovapd': (1, 0x28, 0x29),
    'vmovups': (0, 0x10, 0x11), 'vmovupd': (1, 0x10, 0x11),
    'vmovdqa': (1, 0x6f, 0x7f), 'vmovdqu': (2, 0x6f, 0x7f),
}
SCALAR = {
    'vmovss': (2, 0x10, 0x11), 'vmovsd': (3, 0x10, 0x11),
    'vmovlps': (0, 0x12, 0x13), 'vmovlpd': (1, 0x12, 0x13),
    'vmovhps': (0, 0x16, 0x17), 'vmovhpd': (1, 0x16, 0x17),
}
BROADCAST = {'vpbroadcastb': (0x78, 1), 'vpbroadcastw': (0x79, 2),
             'vpbroadcastd': (0x58, 4), 'vpbroadcastq': (0x59, 8),
             'vbroadcastss': (0x18, 4), 'vbroadcastsd': (0x19, 8),
             'vbroadcastf128': (0x1a, 16), 'vbroadcasti128': (0x5a, 16)}
EXTRACT = {'vpextrb': (0x14, 1), 'vpextrw': (0x15, 2), 'vpextrd': (0x16, 4),
           'vpextrq': (0x16, 8), 'vextractps': (0x17, 4)}
INSERT = {'vpinsrb': (0x20, 1), 'vpinsrw': (0xc4, 2), 'vpinsrd': (0x22, 4), 'vpinsrq': (0x22, 8)}
HALF = {'vextractf128': 0x19, 'vextracti128': 0x39, 'vinsertf128': 0x18, 'vinserti128': 0x38}
OPS = (MOVES.keys() | SCALAR.keys() | BROADCAST.keys() | EXTRACT.keys() | INSERT.keys() |
       HALF.keys() | {'vmovd', 'vmovq', 'vmovddup', 'vzeroupper', 'vaesimc'})


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    vex = Vex(i, operand)
    vector, gpr, mem = vex.vector, vex.gpr, vex.mem
    table, opcode, wide, pp = vex.table, vex.opcode, vex.wide, vex.ctrl & 3

    def scalar(a, size, xmm=False):
        if a.type == X86_OP_MEM:
            vex.body.append(f'uint64_t v; if (!m.read({mem(a, size)}, {size}, v)) return;')
            return 'v'
        if xmm:
            return f'fp::lane<{size}>(m, {vector(a, 16)}, 0)'
        require(a.type == X86_OP_REG and a.size == max(size, 4))
        return gpr(a.reg)

    def output(dst, size, value):
        if dst.type == X86_OP_MEM:
            return f'if (!m.write({mem(dst, size)}, {size}, {value})) return;'
        require(dst.type == X86_OP_REG and dst.size == max(size, 4))
        return f'{gpr(dst.reg)} = {value};'

    if op == 'vzeroupper':
        require(i.bytes == b'\xc5\xf8\x77' and not args)
        return vex.finish('fp::zero_upper(m);')
    if op in SCALAR:
        prefix, load, store = SCALAR[op]
        require(table == 1 and not wide and pp == prefix and opcode in (load, store))
        size = 4 if op == 'vmovss' else 8
        if len(args) == 3:
            # VEX.vvvv supplies the untouched lanes. Capstone normalizes
            # both ModRM directions of register VMOVSS/SD to dst, lhs, src.
            dst, lhs, src = args
            if pp >= 2:
                require(src.type == X86_OP_REG)
            else:
                require(opcode == load and src.type == X86_OP_MEM)
            line = (f'fp::insert_lane<{size}>(m, {vector(dst)}, {vector(lhs)}, '
                    f'{scalar(src, size, True)}, {int(load == 0x16)});')
        else:
            vex.reserved()
            require(len(args) == 2)
            dst, src = args
            if opcode == 0x17:
                require(dst.type == X86_OP_MEM)
                line = output(dst, 8, f'fp::lane<8>(m, {vector(src)}, 1)')
            elif opcode == store:
                require(opcode != 0x13 or not vex.w)
                line = f'if (!m.store_vec<{size}>({mem(dst, size)}, {vector(src)})) return;'
            else:
                require(pp >= 2)
                line = f'if (!m.load_vec<{size}>({mem(src, size)}, {vector(dst)})) return;'
        return vex.finish(line)

    if op not in INSERT and op not in ('vinsertf128', 'vinserti128'):
        vex.reserved()
    if op in MOVES:
        prefix, load, store = MOVES[op]
        require(table == 1 and pp == prefix and opcode in (load, store) and len(args) == 2)
        dst, src = args
        if dst.type == X86_OP_MEM or src.type == X86_OP_MEM:
            write = dst.type == X86_OP_MEM
            data, reg = (dst, src) if write else (src, dst)
            aligned = int(op in ('vmovaps', 'vmovapd', 'vmovdqa'))
            line = (f'if (!fp::transfer<{wide}, {int(write)}, {aligned}>'
                    f'(m, {mem(data, vex.width)}, {vector(reg)})) return;')
        else:
            line = f'fp::copy<{wide}>(m, {vector(dst)}, {vector(src)});'
        return vex.finish(line)
    if op in ('vmovd', 'vmovq'):
        require(table == 1 and not wide and len(args) == 2)
        size = 8 if op == 'vmovq' else 4
        # W selects GPR width on 66 0F 6E/7E. The XMM forms ignore W.
        if pp == 1 and opcode in (0x6e, 0x7e):
            require(vex.w == (size == 8))
        else:
            require(size == 8 and (pp, opcode) in ((2, 0x7e), (1, 0xd6)))
        dst, src = args
        if dst.size == 16:
            fn = 'load_qword' if size == 8 else 'load_dword'
            line = f'fp::{fn}(m, {vector(dst)}, {scalar(src, size, src.size == 16)});'
        else:
            line = output(dst, size, f'fp::lane<{size}>(m, {vector(src)}, 0)')
        return vex.finish(line)
    if op == 'vmovddup':
        require(table == 1 and pp == 3 and opcode == 0x12 and len(args) == 2)
        dst, src = args
        if wide:
            line = f'fp::duplicate_wide(m, {vector(dst)}, {vex.source(src)});'
        else:
            line = f'fp::duplicate_qword(m, {vector(dst)}, {scalar(src, 8, True)});'
        return vex.finish(line)

    require(pp == 1 and vex.w == (op in ('vpextrq', 'vpinsrq')))
    if op in BROADCAST:
        code, size = BROADCAST[op]
        require(table == 2 and opcode == code and len(args) == 2 and (wide or op != 'vbroadcastsd'))
        dst, src = args
        if size == 16:
            require(wide and src.type == X86_OP_MEM)
            line = f'fp::broadcast_half(m, {vector(dst)}, {vex.source(src, 16)});'
        else:
            line = f'fp::broadcast<{size}, {wide}>(m, {vector(dst)}, {scalar(src, size, True)});'
    elif op == 'vaesimc':
        require(table == 2 and opcode == 0xdb and not wide and len(args) == 2)
        line = f'if (!fp::vaesimc(m, {vector(args[0])}, {vector(args[1])})) return;'
    else:
        imm = vex.immediate()
        if op in EXTRACT:
            code, size = EXTRACT[op]
            require(not wide and len(args) == 3)
            dst, src, _ = args
            require((table == 3 and opcode == code) or
                    (table == 1 and size == 2 and opcode == 0xc5 and dst.type == X86_OP_REG))
            line = output(dst, size, f'fp::lane<{size}>(m, {vector(src)}, {imm & (16//size-1)})')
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
                dst, src, _ = args
                if dst.type == X86_OP_MEM:
                    vex.body.append(f'auto* p = m.ram<true>({mem(dst, 16)}, 16); if (!p) return;')
                    bank = 'high' if imm & 1 else 'xmm'
                    line = f'std::memcpy(p, m.{bank} + {16*vector(src)}, 16);'
                else:
                    line = f'fp::vextracti128<{imm & 1}>(m, {vector(dst, 16)}, {vector(src)});'
            else:
                require(len(args) == 4)
                line = (f'fp::insert_half<{imm & 1}>(m, {vector(args[0])}, '
                        f'{vector(args[1])}, {vex.source(args[2], 16)});')
    return vex.finish(line)
