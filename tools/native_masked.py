"""Static VEX streaming and masked transfers over checked guest RAM."""
from fex_regions_aot import require
from native_vex import Vex

# Map, mandatory prefix and opcode. These cache hints use the same aligned
# transfer as VMOVDQA on ordinary, serialized guest RAM.
STREAMING = {'vmovntps': (1, 0, 0x2b), 'vmovntdq': (1, 1, 0xe7), 'vmovntdqa': (2, 1, 0x2a)}
# Load opcode and bytes per mask element. Stores use the next opcode pair.
MASKED = {'vmaskmovps': (0x2c, 4), 'vmaskmovpd': (0x2d, 8),
          'vpmaskmovd': (0x8c, 4), 'vpmaskmovq': (0x8c, 8)}
OPS = STREAMING.keys() | MASKED.keys()


def lower(i, operand=None):
    op, args = i.mnemonic, i.operands
    vex = Vex(i, operand)
    mask_arg = ''
    if op in STREAMING:
        vex.reserved()
        require(len(args) == 2 and (vex.table, vex.ctrl & 3, vex.opcode) == STREAMING[op])
        write = op != 'vmovntdqa'
        mem, data = args if write else reversed(args)
        call = f'fp::transfer<{vex.wide}, {int(write)}, 1>'
    else:
        # A bound, full-width proof would fault on an inactive lane.
        require(op in MASKED and operand is None and len(args) == 3)
        opcode, size = MASKED[op]
        require(vex.table == 2 and (vex.ctrl & 3) == 1 and vex.w == (op == 'vpmaskmovq'))
        require(vex.opcode in (opcode, opcode + 2))
        write = vex.opcode == opcode + 2
        mem, mask, data = args if write else reversed(args)
        mask_arg = f', {vex.vector(mask)}'
        call = f'fp::masked_transfer<{size}, {vex.wide}, {int(write)}>'
    params = f'm, {vex.mem(mem, vex.width)}, {vex.vector(data)}{mask_arg}'
    return vex.finish(f'if (!{call}({params})) return;')
