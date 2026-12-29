"""Register and memory roots and reciprocal estimates, with split-bank aliases."""


def forms():
    for op in ('c5f851', 'c5fc51', 'c5f951', 'c5f852', 'c5f853', 'c5fc52', 'c5fc53'):
        yield op + 'c2'
        yield op + 'c0'
        yield op + '07'
    for op in ('c5f351', 'c5f252', 'c5f253'):
        for registers in ('c2', 'c0', 'ca', 'c9'):
            yield op + registers
        yield op + '07'
    yield from ('c4417851d3', 'c4417c51d3', 'c4413351d3', 'c4413252d3', 'c4413253d3')


def excluded():
    # Scalar L=1, noncanonical X without SIB and memory overrides.
    yield from ('c5f751c2', 'c5f652c2', 'c5f653c2', 'c4a17851c2', '67c5f85107', '64c5f25307')
