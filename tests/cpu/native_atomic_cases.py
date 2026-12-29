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
    # Byte and word INC/DEC, indexed XADD and CMPXCHG. R8B and R8W
    # can be both the SIB index and the destination of the old value.
    for prefix in ('f042fe', '66f042ff'):
        yield from (prefix + '04c7', prefix + '0cc7')
    yield from ('f0420fc00cc7', 'f066420fc10cc7', '66f0420fb10cc7',
                'f0460fc004c7', 'f066460fc104c7')
    # ADD and SUB, including signed imm8 and full encoded immediates.
    yield from ('f0000f', 'f066010f', 'f06642010cc7', 'f0830780',
                'f0810700000080', 'f0428104c7ffffffff',
                'f066290f', 'f0290f', 'f048290f', 'f06642290cc7',
                'f06642832cc780', 'f06642812cc70080')
    # OR/AND with register sources, including a legacy high byte.
    for byte, wide in (('08', '09'), ('20', '21')):
        yield from ('f0' + byte + '0f', 'f042' + byte + '0cc7',
                    'f066' + wide + '0f', 'f042' + wide + '0cc7', 'f048' + wide + '0f')
    yield from ('f00827', 'f0210f', 'f04a210cc7')
    # OR/AND immediate groups /1 and /4, plus dword XOR.
    for plain, sib in (('0f', '0cc7'), ('27', '24c7')):
        yield from (f'f080{plain}80', f'f06683{plain}ff', f'f06681{plain}0180',
                    f'f04283{sib}80')
    yield from ('f048830fff', 'f048810f00000080', 'f0428024c77f', 'f0428124c700000080',
                'f0310f', 'f0833780')
    # The signed EDX index changes both the bit and the accessed word.
    # An imm8 of 0xff still selects bit 31 in the nominal dword.
    for opcode, rm in (('ab', '2f'), ('b3', '37')):
        yield from (f'f00f{opcode}17', f'f0420f{opcode}14c7',
                    f'f00fba{rm}20', f'f00fba{rm}ff')
    # Alternate prefix order, address and accumulator aliases, AH vs SPL
    # and R12B, and the short REX.W accumulator exchange.
    yield from ('66f00fc10f', 'f0480fc13f', '48873f', 'f00fb027', 'f00fc027',
                '8627', 'f0408627', 'f0448627', '4991', '4d87d3')


def excluded():
    # Overrides, duplicate prefixes, unqualified widths and unlocked CAS/XADD.
    for op in ('f0ff07', 'f0480fc70f', 'f00fc00f', '48870f'):
        yield '64' + op
        yield '67' + op
    yield from ('f0f0ff07', '6666870f', '4040870f', '66860f', '87c8', 'f0f0010f',
                'f0660fab17', 'f0480fb317', '67f00fab17', '64f00fba37ff',
                'f00fc70f', '480fc70f', '480fb10f', '480fc10f')
