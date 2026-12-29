"""Synthetic byte swaps, memory barriers and nonfaulting cache hints."""


def forms():
    yield from ('0fc8', '410fca', '480fc8')
    # MOVBE to/from [rdi], then an unaligned SIB with the data register
    # also supplying the index. The address must use the original R8.
    for prefix, indexed in (('66', '6646'), ('', '46'), ('48', '4e')):
        for opcode in ('0f38f0', '0f38f1'):
            yield prefix + opcode + '07'
            yield indexed + opcode + '444701'
    yield from ('0faef0', '0faee8', '0faef8', 'f390')
    # PREFETCHNTA [rdi + 2*r8 + 1] crosses into unmapped space on seed 62.
    yield '420f18444701'
    # The extra page displacement keeps each hint unmapped on every seed.
    yield from ('0f188700100000', '0f188f00100000', '0f0d8f00100000',
                '420f188c4700100000', '420f189c4700100000', '420f0d8c4700100000')


def excluded():
    # Undefined 16-bit BSWAP, conflicting MOVBE widths, address and segment
    # overrides, and wait instructions in the same opcode group as fences.
    yield from ('660fc8', '66480f38f007', '670f38f107', '640f38f007',
                '670f180f', '640f0d0f', '660faef0', 'f30faef0')
