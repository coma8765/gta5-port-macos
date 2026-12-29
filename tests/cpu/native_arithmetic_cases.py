"""Wrapping, saturation, widening multiplication and reductions on packed lanes."""


def forms():
    # Distinct operands, RHS alias, and a checked full-width memory read.
    # Include the narrow forms even when the inventory only uses YMM.
    for prefix, vex3, unary in (('c5f1', 'c4e271', 'c4e279'), ('c5f5', 'c4e275', 'c4e27d')):
        for opcode in ('d4', 'fb', 'fc', 'f8', 'd5', 'f4', 'f6', 'e0', 'e3', 'dc', 'd8', 'd9'):
            yield from (prefix + opcode + src for src in ('c2', 'c0', '07'))
        yield prefix + 'd8ca'  # VPSUBUSB with the first input overwritten
        for opcode in ('40', '28', '02'):
            yield from (vex3 + opcode + src for src in ('c2', 'c0', '07'))
        for opcode in ('1c', '1d', '1e'):
            yield from (unary + opcode + src for src in ('c2', 'c0', '07'))
    # First unsigned minimum with ties, high registers, and in-place writes.
    yield from ('c4e27941c2', 'c4e27941c0', 'c4427941db', 'c4e2794107', 'c4422d28d3', 'c4412dd4d3')
    # [rdi + r8*2 + 1] is deliberately unaligned.
    for prefix in ('c4a171f8', 'c4a175f8', 'c4a171fb', 'c4a175fb', 'c4a175fc', 'c4a175d4',
                   'c4a175d8', 'c4a27140', 'c4a27540', 'c4a27528', 'c4a27d1e'):
        yield prefix + '444701'


def excluded():
    # Address and segment overrides, noncanonical X on a register, SSE and EVEX.
    yield from ('67c5f5d407', '64c4e2714007', 'c4a27941c2', '660fd4c1', '62f1f548d4c2',
                '67c5f5d807', '64c5f1d807', 'c4a175d8c2')
