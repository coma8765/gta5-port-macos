"""FMA3 orders, signs, VEX bank widths, aliases and exact memory operands."""


def forms():
    for op in ('96', '97', 'a6', 'a7', 'b6', 'b7'):
        for control in ('71', '75', 'f1', 'f5'):
            yield f'c4e2{control}{op}c2'
        yield f'c4e271{op}c0'
    yield from ('c4e271b707', 'c4a2f5a6444701')

    for base in (0x98, 0xa8, 0xb8):
        for signs in (0, 2, 4, 6):
            op = base + signs
            # Packed XMM/YMM and scalar XMM, single and double precision.
            for control in (0x71, 0xf1):
                yield f'c4e2{control:02x}{op:02x}c2'
                yield f'c4e2{control+4:02x}{op:02x}c2'
                yield f'c4e2{control:02x}{op+1:02x}c2'
            # Old destination as the final operand. High registers with
            # first input equal to the destination or all inputs identical.
            yield f'c4e271{op+1:02x}c0'
            yield f'c442a9{op+1:02x}d3'
            yield f'c4422d{op:02x}d2'

    yield from ('c4e2f1abc0', 'c4e2f1a8c0', 'c4e271b8c0', 'c4e275a8c0', 'c4e2f1a807', 'c44229abd3')
    # [rdi] and unaligned [rdi + r8*2 + 1]. Odd opcodes read just one
    # element. VEX.L selects a full 32-byte read for the packed forms.
    for control, opcodes in (('71', '98 99 9a 9b 9d 9e 9f ac ae af ba bb bd be bf'),
                             ('f1', '98 99 9c 9d 9f ad af b9 bb bf'),
                             ('75', '98 ba bc'),
                             ('f5', '98 b8')):
        for opcode in opcodes.split():
            yield f'c4e2{control}{opcode}07'
            yield f'c4a2{control}{opcode}444701'


def excluded():
    # Wide scalar, address/segment overrides, noncanonical register X,
    # and EVEX.
    yield from ('c4e27599c2', 'c4e2f5bfc2', '67c4e2719807', '64c4e2f1bd07',
                'c4a27198c2', '62f2750898c2', '67c4e2719607', '64c4e2719707')
