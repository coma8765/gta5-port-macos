"""Register and memory roots and reciprocal estimates, with split-bank aliases."""


def forms():
    for op in ('c5f851', 'c5fc51', 'c5fd51', 'c5f951', 'c5f852', 'c5f853', 'c5fc52', 'c5fc53'):
        yield op + 'c2'
        yield op + 'c0'
        yield op + '07'
    for op in ('c5f351', 'c5f252', 'c5f253'):
        for registers in ('c2', 'c0', 'ca', 'c9'):
            yield op + registers
        yield op + '07'
    yield from ('c4a17c51444701', 'c4a17d51444701', 'c4417d51d3', 'c4417c52d3', 'c4417c53d3')
    yield from ('c4417851d3', 'c4417c51d3', 'c4413351d3', 'c4413252d3', 'c4413253d3')


def excluded():
    # Scalar L=1, noncanonical X without SIB and memory overrides.
    yield from ('c5f751c2', 'c5f652c2', 'c5f653c2', 'c4a17851c2', '67c5f85107', '64c5f25307')
    yield from ('67c5fc5107', '64c5fc5107', 'c4a17d51c2', 'c4a17c52c2', 'c4a17c53c2')
