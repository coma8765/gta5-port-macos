"""Synthetic masked and aligned streaming memory operations."""


def forms():
    # RDI points 36 bytes into the page and R8 holds 2. Bias both the
    # simple and indexed addresses to a 32-byte boundary.
    for width in (0, 4):
        for prefix, ctrl, opcode in ((0xe1, 0x78, '2b'), (0xe1, 0x79, 'e7'), (0xe2, 0x79, '2a')):
            yield f'c4{prefix:02x}{ctrl + width:02x}{opcode}47fc'
            yield f'c4{prefix ^ 0xc0:02x}{ctrl + width:02x}{opcode}5447f8'
    yield from ('c5f82b47fc', 'c5f9e747fc')
    # Data and mask alias in both directions. Exercise unaligned accesses
    # with an extended index and a high register in ModRM.reg.
    for width in (0, 4):
        for ctrl, load in ((0x71, 0x2c), (0x71, 0x2d), (0x71, 0x8c), (0xf1, 0x8c)):
            for opcode in (load, load + 2):
                yield f'c4e2{ctrl + width:02x}{opcode:02x}0f'
                yield f'c422{ctrl + width:02x}{opcode:02x}544701'
    # Load [RDI] into YMM10 with either YMM1 or YMM10 as the mask.
    for opcode in ('2c', '8c'):
        yield f'c46275{opcode}17'
        yield f'c4622d{opcode}17'


def excluded():
    # Segment overrides and 32-bit addresses must remain checked, as must
    # legacy and EVEX encodings with matching mnemonics.
    for op in ('c5f82b07', 'c5f9e707', 'c4e2792a07', 'c4e2752e07', 'c4e2f58c07', 'c4e2718e07'):
        yield '64' + op
        yield '67' + op
    yield from ('660f382a07', '660fe707', '0f2b07', '62027d082a07')
