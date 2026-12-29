"""Synthetic memory updates at [rdi] and [rdi + r8*8]."""


def forms():
    # Byte INC/DEC and dword OR with ECX, both direct and indexed.
    yield from ('f0fe07', 'f0fe0f', 'f0090f', 'f042fe04c7', 'f042fe0cc7', 'f042090cc7')
    # Dword and qword INC, DEC, XADD and ADD, with and without a SIB.
    for rex, indexed in (('', '42'), ('48', '4a')):
        for opcode, modrm in (('ff', '07'), ('ff', '0f'), ('0fc1', '0f'), ('01', '0f')):
            yield 'f0' + rex + opcode + modrm
            yield 'f0' + indexed + opcode + ('04c7' if modrm == '07' else '0cc7')
    yield from ('f066ff07', 'f066ff0f', 'f0660fc10f', 'f00fc00f')
    # CMPXCHG16B, byte and word CMPXCHG and indexed byte CMPXCHG.
    yield from ('f0480fc70f', 'f00fb00f', 'f0660fb10f', 'f0420fb00cc7')
    # Implicit and explicit locking, then the register-only exchange.
    yield from ('48870f', '860f', '66870f', '4a870cc7', '42860cc7',
                'f0870f', 'f0860f', '66f0870f', '4887c8')
    # Sign-extended immediates and indexed OR with a register source.
    yield from ('f048830780', 'f048810700000080', 'f0832780', 'f0812700000080',
                'f0830fff', 'f0810f00000080', 'f04a090cc7', 'f0812f00000080')
    # Alternate prefix order, address and accumulator aliases, AH vs SPL
    # and R12B, and the short REX.W accumulator exchange.
    yield from ('66f00fc10f', 'f0480fc13f', '48873f', 'f00fb027', 'f00fc027',
                '8627', 'f0408627', 'f0448627', '4991', '4d87d3')


def excluded():
    # Overrides, duplicate prefixes, unqualified widths and unlocked CAS/XADD.
    for op in ('f0ff07', 'f0480fc70f', 'f00fc00f', '48870f'):
        yield '64' + op
        yield '67' + op
    yield from ('f0f0ff07', '6666870f', '4040870f', '66860f', '87c8', 'f066010f',
                'f00fc70f', '480fc70f', '480fb10f', '480fc10f')
