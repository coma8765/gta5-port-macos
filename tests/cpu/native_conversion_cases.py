"""Synthetic conversion cases for the native differential harness."""


def forms():
    # Exact scalar widths and non-destructive merge, including dst == lhs.
    yield from ('c5f25a07', 'c5f25a0f', 'c4a1725a444701')
    for opcode in ('0a', '0b'):
        for mode in ('00', '01', '02', '03', '04', '08', 'ff'):
            yield f'c4e371{opcode}07{mode}'
            yield f'c4a371{opcode}4c4701{mode}'

    # F16C register aliases, exact-width memory operands and extended SIB.
    # High immediate bits are ignored. Bit 2 selects guest MXCSR rounding.
    for control in ('79', '7d'):
        for source in ('c0', 'c2', '07'):
            yield f'c4e2{control}13{source}'
        yield f'c4a2{control}13444701'
        for mode in (0, 1, 2, 3, 4, 255):
            for prefix, dest in (('e3', 'c0'), ('e3', 'd1'), ('e3', '17'), ('a3', '544701')):
                yield f'c4{prefix}{control}1d{dest}{mode:02x}'

    # Signed dword to double reads half as many bytes as it produces.
    for prefix in ('c5fa', 'c5fe'):
        for source in ('c0', 'c2', '07'):
            yield prefix + 'e6' + source
    yield from ('c4a17ee6444701', 'c5f85b07', 'c4a1785b444701')
    # Rounded GPR writes zero-extend, including integer indefinite.
    yield from ('c5fb2dc2', 'c4417b2dd3', 'c5fb2dc0')
    # VCVTSS2SI includes an address overwritten by its own result. VCVTPS2DQ
    # includes a split-register alias and unaligned extended SIB addressing.
    yield from ('c5fa2dc2', 'c4417a2dd3', 'c5fa2d07', 'c5fa2d3f', 'c4a17a2d444701')
    yield from ('c5fd5bc2', 'c4417d5bd3', 'c5fd5bc0', 'c5fd5b07', 'c4a17d5b444701')


def excluded():
    # Address/segment overrides, scalar L=1 and unsupported 64-bit result.
    yield from ('67c4e3791d1704', '64c4e2791307', 'c5ff2dc2', 'c441fb2dd3')
    yield from ('67c5fa2d07', '64c5fd5b07', 'c5fe2dc2', 'c441fa2dd3')
