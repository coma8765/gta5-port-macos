"""Immediate, shared and independent packed shift counts."""


def forms():
    for prefix, logical, arithmetic in (('c5f1', 'c4e2f145', 'c4e27146'),
                                        ('c5f5', 'c4e2f545', 'c4e27546')):
        # VEX.vvvv names the destination for immediates. Alias the right
        # shift and use distinct registers for the left shift.
        for count in (0, 1, 63, 64, 65, 255):
            for op in ('73d1', '73f0'):
                yield f'{prefix}{op}{count:02x}'
        # Alias the data or the count register. A shared count is always
        # XMM/m128, while per-lane operands follow the destination width.
        for op in (prefix + 'd3', prefix + 'f3', logical, arithmetic):
            yield from (op + rm for rm in ('c2', 'ca', 'd2', '07'))
    for count in (0, 1, 15, 16, 17, 255):
        yield f'c5f571e1{count:02x}'
    # High register and indexed memory forms.
    yield from ('c4c12d73d23f', 'c4a2f545444701', 'c4a27146444701')


def excluded():
    # Address and segment overrides, unused VEX.X, W=1 immediate, SSE, EVEX.
    yield from ('67c5f5f307', '64c4e2f14507', 'c4a2f545c2', 'c4e1f573d200',
                '660f73f03f', '62f1f50873d201')
