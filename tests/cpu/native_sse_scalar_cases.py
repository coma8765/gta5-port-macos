"""Legacy scalar operands, destructive aliases and extended registers."""


def forms():
    # Signed conversions with both GPR widths and high XMM / GPR indices.
    for prefix in ('f20f2d', 'f2480f2d', 'f30f2d', 'f3480f2d', 'f30f2a', 'f3480f2a'):
        yield prefix + 'c1'
    yield from ('f2450f2dc1', 'f24d0f2dc1', 'f34d0f2dc1', 'f34d0f2ac1')
    for mandatory, opcode in (('f2', '58'), ('f2', '51'), ('f3', '51'),
                               ('f3', '59'), ('f2', '5c')):
        yield mandatory + '0f' + opcode + 'c1'
        yield mandatory + '0f' + opcode + 'c0'
        yield mandatory + '450f' + opcode + 'c1'
        yield mandatory + '0f' + opcode + '07'
    # High scalar destinations and aligned packed OR from [rdi].
    yield from ('f3440f5907', 'f2440f5c07', '660f5607', '66440f5607')


def excluded():
    # Address-size, segment and redundant mandatory prefixes.
    yield from ('67f30f5907', '64f20f5c07', '65660f5607', 'f2f30f51c1')
