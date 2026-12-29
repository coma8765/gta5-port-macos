"""Exact-width VEX integer widening and lane-local unsigned packing."""


def forms():
    # VPMOVSX/ZX destinations cover both widths, including an aliased XMM
    # source, a direct memory read and an unaligned extended SIB with WIG=1.
    for base in (0x20, 0x30):
        for op in range(base, base + 6):
            for ctrl in (0x79, 0x7d):
                for rm in ('c2', 'c0', '07'):
                    yield f'c4e2{ctrl:02x}{op:02x}{rm}'
                yield f'c4a2{ctrl | 128:02x}{op:02x}444701'
    # VPACKUSWB keeps each pair of 128-bit halves independent. Alias either
    # source with the destination, then exercise high-numbered registers.
    yield from ('c5f567c2', 'c5f567c0', 'c5f567ca', 'c4412d67d3')


def excluded():
    # Address and segment overrides, an unused index on a register and SSE.
    yield from ('67c4e27d3307', '64c4e2792207', 'c4a27d23c0', '660f382307')
