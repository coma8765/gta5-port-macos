"""Synthetic lane-routing instructions for the checked differential tests."""


def forms():
    # Old destination as the left or right source, unaligned and indexed
    # memory, and selectors that ignore the entire memory input.
    for ctrl in ('71', '75'):
        for op in ('0c', '0d'):
            for operands in ('c2a5', 'ca4c', 'd236', '0700'):
                yield f'c4e3{ctrl}{op}{operands}'
            yield f'c4a3{ctrl}{op}44470181'
        for count in (0, 1, 15, 16, 17, 31, 32, 255):
            yield f'c4e3{ctrl}0fd2{count:02x}'
        yield f'c4e3{ctrl}0f0707'

    for ctrl in (0x70, 0x71, 0x74, 0x75):
        for op in ('14', '15'):
            for src in ('c2', 'ca', 'd2', '07'):
                yield f'c5{ctrl | 128:02x}{op}{src}'
            yield f'c4a1{ctrl:02x}{op}444701'
    yield from ('c5f16dc2', 'c5f56dd2', 'c5fa12c0', 'c5fe1207')
    # VMOVSLDUP with distinct and aliased YMM registers. VUNPCKHPS
    # overwrites its left input while interleaving an unaligned m256.
    yield from ('c4417e12d3', 'c5fe12c0', 'c5f4150f')
    # VPSHUFLW at [rdi + 4*r8 + 1]. Broadcast, reverse or swap word
    # pairs in the low qword of each 128-bit half.
    for selector in ('00', '1b', '4e', 'ff'):
        yield f'c4a17f70448701{selector}'
    for prefix in ('fa', 'fb', 'fe', 'ff'):
        for src in ('c2', 'c0', '07'):
            yield f'c5{prefix}70{src}1b'

    # Cross-bank qwords, 128-bit halves, and explicit dword indices.
    for op in ('00', '01'):
        for operands in ('c21b', 'c072', '071b'):
            yield f'c4e3fd{op}{operands}'
        yield f'c4a3fd{op}44470193'
    for op in ('06', '46'):
        for operands in ('c213', 'ca21', 'd203', '0788', '0712'):
            yield f'c4e375{op}{operands}'
        yield f'c4a375{op}44470132'
    for op in ('16', '36', '0c'):
        for src in ('c2', 'ca', 'd2', '07'):
            yield f'c4e275{op}{src}'
        yield f'c4a275{op}444701'
    yield from ('c4e2710cc2', 'c4422d16d3', 'c443fd01d31b')


def excluded():
    # Segment and address overrides, noncanonical X on register sources,
    # invalid VBLENDPS.W, and address-size override on legacy PALIGNR.
    yield from ('64c4e3750c0700', '67c4e2753607', 'c4a3fd01c21b',
                'c4a3750fc201', 'c4e3f50cc201', '67660f3a0f0701')
