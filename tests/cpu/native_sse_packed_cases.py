"""Legacy packed XMM operations with a live destination and upper bank."""


def forms():
    # Distinct inputs and destructive aliases, including saturation and PSHUFB.
    for op in ('d8', 'eb', 'ef', 'ed', 'ec', 'de', 'fd', 'd5', 'e8', 'db', '74',
               '3804', 'dc', '64', 'df', 'f9', 'e5', 'fc', '60', '61', '62', '6c',
               '68', '69', '6a', '6d', '67', '63', '3800'):
        yield from (f'660f{op}ca', f'660f{op}c9')
    for op in ('d5', 'db', 'ef', 'ec', 'd8', 'ed', 'e5', 'fd', '6d', '6c', '68', '60', '3800'):
        yield f'660f{op}0f'
    # XMM10/XMM11, then [rdi + r8*2 - 4] with an extended destination.
    yield from ('66450f3804d3', '66450fdfd2', '66450f67d3', '66450f3800d3')
    for op in ('60', '68'):
        yield f'66460f{op}5447fc'
    for opcode in ('71e1', '71d1', '73d9', '73f9'):
        for imm in ('00', '01', '0f', '10', '11', 'ff'):
            yield f'660f{opcode}{imm}'
        yield f'66410f{opcode}07'
    for prefix in ('66', 'f3', 'f2'):
        for imm in ('00', '1b', '4e', 'e4', 'ff'):
            yield f'{prefix}0f70ca{imm}'
        yield from (f'{prefix}0f70c91b', f'{prefix}450f70d34e')


def excluded():
    # Segment or address overrides, register-count shifts and EVEX.
    yield from ('64660fdb07', '67660f380007', '67f30f70071b', '660fe1ca',
                '660fd1ca', '62f17508efca')
