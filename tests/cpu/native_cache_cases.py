"""Cache-line clearing, cache maintenance and non-faulting prefetch hints."""


def forms():
    # RAX, EAX, [RDI] and [RDI+R8*8].
    yield from ('0f01fc', '670f01fc', '660fae37', '66420fae34c7',
                '0fae3f', '420fae3cc7', '0f1817', '420f1814c7')


def excluded():
    # Prefixes outside the checked encodings, plus distinct CLFLUSHOPT.
    yield from ('660f01fc', '480f01fc', '670fae3f', '64660fae37',
                '660f1817', '670f1817', '660fae3f')
