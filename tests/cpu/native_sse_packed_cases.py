"""Legacy packed XMM operations with a live destination and upper bank."""


def forms():
    # Distinct inputs and destructive aliases, including saturation and PSHUFB.
    for op in ('d8', 'eb', 'ef', 'ed', 'ec', 'de', 'fd', 'd5', 'e8', 'db', '74',
               '3804', 'dc', '64', 'df', 'f9', 'e5', 'fc', '60', '61', '62', '6c',
               '68', '69', '6a', '6d', '67', '63', '3800', 'fe', '76'):
        yield from (f'660f{op}ca', f'660f{op}c9')
    for op in ('d5', 'db', 'ef', 'ec', 'd8', 'ed', 'e5', 'fd', 'fe', '6d', '6c', '68', '60', '3800'):
        yield f'660f{op}0f'
    # XMM10/XMM11, then [rdi + r8*2 - 4] with an extended destination.
    yield from ('66450f3804d3', '66450fdfd2', '66450f67d3', '66450f3800d3')
    yield from ('0f57ca', '0f57c9', '460f575447fc')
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
    for op, bits in (('72f1', 32), ('72d1', 32), ('72e1', 32), ('73f1', 64), ('73d1', 64)):
        for count in (0, 1, bits - 1, bits, 255):
            yield f'660f{op}{count:02x}'
    for imm in ('00', '0f', '10', '1f', '20', 'ff'):
        yield '660f3a0fca' + imm
    for imm in ('00', '01', '02', '03', 'fd'):
        yield '660fc6ca' + imm
    yield from ('66450f3a0fd207', '66450fc6d202')

    # Legacy rounds consume the original destination and retain YMMH.
    for op in ('dc', 'dd', 'de', 'df'):
        yield from (f'660f38{op}ca', f'660f38{op}c9', f'660f38{op}0f')
    for imm in ('00', '01', '10', '11', 'ee', 'ff'):
        yield '660f3a44ca' + imm
    yield from ('66450f3a44d211', '660f3adfca1b', '660f3adfc900', '66450f3adfd3ff')


def excluded():
    # Segment or address overrides, register-count shifts and EVEX.
    yield from ('64660fdb07', '67660f380007', '67f30f70071b', '660fe1ca',
                '660fd1ca', '62f17508efca')
