"""Legacy XMM copies, partial writes and bitfield insertion."""


def forms():
    # Both ModRM directions, aliasing and extended XMM or GPR operands.
    for prefix, opcodes in (('66', ('6f', '7f', '6e', '7e', 'd6')),
                            ('f3', ('6f', '7f', '7e', '10', '11')),
                            ('f2', ('10', '11'))):
        for op in opcodes:
            yield from (prefix + '0f' + op + rm for rm in ('c1', 'c0', '07'))
            yield prefix + '450f' + op + 'd3'
            # Aligned MOVDQA uses [rdi + 2*r8]. Other moves use one byte more.
            indexed = '0447' if prefix == '66' and op in ('6f', '7f') else '444701'
            yield prefix + '420f' + op + indexed
    # REX.W MOVQ selects a 64-bit GPR or a qword memory operand.
    for op in ('6e', '7e'):
        yield from ('66480f' + op + rm for rm in ('c1', '07'))
        yield '664d0f' + op + 'd3'
        yield '664a0f' + op + '444701'
    for op in ('12', '13', '16', '17'):
        yield '0f' + op + '07'
        yield '460f' + op + '444701'
    # PINSRW selects one of eight words. The other immediate bits are ignored.
    for imm in ('00', '03', 'ff'):
        yield from (src + imm for src in ('660fc407', '66460fc4444701', '66450fc4d3'))
    # INSERTQ takes length first, then bit position. 0 means full width.
    yield from ('f20f78c10000', 'f20f78c11020', 'f20f78c0013f', 'f2450f78d3c8f8')


def excluded():
    # Undefined bit ranges, register-controlled INSERTQ, address and segment
    # overrides, repeated or conflicting mandatory prefixes.
    yield from ('f20f78c10001', 'f20f78c1023f', 'f20f79c1', '670f1607',
                '64f30f1107', '66660f6fc1', '66f30f1007')
