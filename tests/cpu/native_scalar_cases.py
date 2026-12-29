"""Synthetic static scalar forms for the checked differential harness."""
from capstone.x86_const import X86_OP_IMM


def undefined_flags(i):
    """Ignore only undefined arithmetic flags. Keep preserved bits in the comparison."""
    op = i.mnemonic.removeprefix('lock ')
    defined = {
        'bsf': 0x40, 'bsr': 0x40, 'tzcnt': 0x41, 'lzcnt': 0x41,
        'bt': 0x41, 'btc': 0x41, 'btr': 0x41, 'bts': 0x41,
        'blsr': 0x8c1, 'blsi': 0x8c1, 'blsmsk': 0x8c1, 'bzhi': 0x8c1,
        'bextr': 0x841, 'mul': 0x801, 'imul': 0x801, 'div': 0, 'idiv': 0,
        'and': 0x8c5, 'or': 0x8c5, 'xor': 0x8c5,
    }
    if op in defined:
        yield f'm.undefined_flags = {0x8d5 & ~defined[op]};'
    if op in ('rol', 'ror', 'shl', 'shr', 'sar', 'shld', 'shrd'):
        bits = i.operands[0].size * 8
        src = i.operands[-1]
        count = src.imm if src.type == X86_OP_IMM else 'm.r[1]'
        yield f'const unsigned masked = {count} & {63 if bits == 64 else 31};'
        yield 'if (masked > 1) m.undefined_flags |= 0x800;'
        if op not in ('rol', 'ror'):
            yield 'if (masked) m.undefined_flags |= 0x10;'
        if bits < 32 and op in ('shl', 'shr'):
            yield f'if (masked >= {bits}) m.undefined_flags |= 1;'
        if bits == 16 and op in ('shld', 'shrd'):
            yield 'if (masked > 16) m.undefined_flags |= 0x8d5;'


def forms():
    # REPZ RET uses the same validated stack target as RET, independent of RCX.
    yield 'f3c3'
    # Partial-register ROL including AH, extended words and masked counts.
    for count in (0, 1, 8, 16, 31, 32, 255):
        for form in ('c0c4', '41c0c3', '66c1c0', '6641c1c1'):
            yield f'{form}{count:02x}'
    # BMI controls aliasing the destination and disp32 / indexed inputs.
    yield from ('c4e2e8f7c1', 'c4e2e8f7d1', 'c4e268f707', 'c4e268f787f0ffffff',
                'c4e268f5c1', 'c4e268f5d1', 'c4a268f5444701')
    # MULX outputs distinct, aliased with implicit RDX or each other.
    yield from ('c4e2f3f6c3', 'c4e2f3f6d3', 'c4e2fbf6c1', 'c4e2ebf6ca')
    yield from ('66f7f1', '6641f7f2', '66f7f0', '0faf05', '0fbbd0', '0fbbd2',
                '420fba24471f', '480fba27ff')
    # Both RIP-relative and ordinary memory, with a register/address alias.
    yield from ('f00fb10d', '870d', 'f00fb10f', '873f')


def integer_forms():
    # Legacy high lanes alias their parent GPR. Indexed [RDI+RSI*2+1]
    # has no REX prefix, unlike the R8-indexed updates below.
    yield from ('8827', '882f', '8837', '883f', '88647701', '88e0', '88ea',
                '88fc', '3837', '5c', 'f5')
    # FS offsets of both signs, padded RIP-relative LEA and 32-bit wrap.
    yield from ('66666664488b042520000000', '644c8b1425e0ffffff',
                '64c704252000000078563412', '64c70425e0ffffffffffffff',
                '66488d05e0ffffff', '678d81f0ffffff', '678d4488ff')
    yield from ('fe07', 'fe0f', '42fe444701', '42fe4c4701', 'f617', '42f6544701',
                'f717', '42f7544701', '48f717', '66f717', '42f65c4701', '66f71f', 'f71f', '48f71f')
    # Byte and indexed dword NEG, AL * m8 -> AX, and TZCNT aliasing its index.
    yield from ('f61f', '42f75c4701', '42f6644701', 'f3420fbc444701', 'f3460fbc444701')

    # RCX supplies the source, including zero. Also alias the destination.
    for opcode in ('0fbc', '0fbd', '480fbd', 'f30fbc', 'f30fb8', 'f3480fb8'):
        yield opcode + 'c1'
        yield opcode + 'c9'
    yield from ('450fbcca', '450fbdca', 'f3450fbcca', 'f30fbc07', 'f3480fbc07')
    for rex, indexed in (('', '42'), ('48', '4a')):
        yield 'f3' + rex + '0fb807'
        yield 'f3' + indexed + '0fb8444701'

    # RDX is the bit index, or both the index and the modified operand.
    for opcode in ('0fb3', '0fab', '480fbb'):
        yield opcode + 'd0'
        yield opcode + 'd2'
    for rm in ('e8', 'f0', 'f8'):
        for bit in (0, 63, 64, 255):
            yield f'480fba{rm}{bit:02x}'
        yield f'0fba{rm}1f'

    # BLSR, BLSMSK and BLSI select the destination in VEX.vvvv.
    for rm in ('c9', 'd1', 'd9'):
        for ctrl in ('78', '70', 'f8', 'f0'):
            yield 'c4e2' + ctrl + 'f3' + rm
    yield from ('c4e278f30f', 'c4e278f34f01', 'c4c2b0f3d9')
    yield from ('c4e278f31f', 'c4e2f8f31f', 'c4e2c0f31f')
    # PEXT can replace either input or use one register as data and mask.
    yield from ('c4e2f2f5c2', 'c4e2f2f5ca', 'c4e2f2f5d2', 'c4e2f2f5c9')

    # BEXTR and BZHI use [RDI] or [RDI+R8*2+1] and a control in RDX.
    # Cover aliases with the address base and with the control register.
    for opcode in ('f7', 'f5'):
        for rm in ('07', '17', '3f'):
            yield 'c4e2e8' + opcode + rm
        yield 'c4a2e8' + opcode + '444701'

    # MUL reads the old AL, EAX or RAX even when its source aliases an
    # output. Contrast AH with SPL at the same ModRM byte.
    yield from ('f6e0', 'f6e1', 'f6e4', '40f6e4', 'f627', 'f7e0', 'f7e2',
                '41f7e2', 'f727', '48f727', '48f76701')
    # Signed full products and two-operand IMUL with a RIP-relative source.
    # The generator appends disp32 for the last form.
    yield from ('48f7e8', '48f7ea', '49f7e9', '48f72f', '480faf3f', '480faf05')
    # MULX can replace RDX, the address base, or both destinations at once.
    yield from ('c4e2f3f607', 'c4a2f3f6444701', 'c4e2ebf64701', 'c4e2f3f63f', 'c4e2fbf607')
    yield from ('66f737', '6642f7744701')
    # IDIV reads AX or DX:AX before writing the partial outputs.
    yield from ('6699', 'f6f9', 'f6fc', '66f7f9', '66f7f8')

    # ADC/SBB with overlapping byte lanes, both memory directions, and
    # negative immediates sign-extended at the encoded width.
    yield from ('10c0', '10e0', '10c4', '18c0', '18e0', '18c4', '4110c1', '4118c1',
                '1027', '1a27', '6611c8', '6619c0', '4811c8', '481307', '481907',
                '190f', '1b0f', '488317ff', '831780', '831f01', '48831fff',
                '66150080', '481d00000080', '481b07', '48110f', '110f',
                '668317ff', '428354470180', '801fff')
    for prefix in ('66', 'f3'):
        yield from (prefix + '480f38f6c1', prefix + '480f38f6c0', prefix + '4d0f38f6d1')
    for imm in ('00', '7f', '80', 'ff'):
        for prefix in ('80d0', '80d8', '6683d0', '664183d2', '6683d8', '4883d8'):
            yield prefix + imm
    # ADCX EAX,ECX and ADCX R10D,R10D preserve all flags except carry.
    yield from ('660f38f6c1', '66450f38f6d2', 'f30f38f6c1', 'f3450f38f6d2')

    # D0/D1 implicit one, CL aliases (including CH), and extended registers.
    yield from ('d0c4', '66d1c0', '66d1c8', '6641d1c9', 'd2c1', 'd2cd', 'd2c8',
                'd2e5', 'd2ed', 'd2fd', 'd3c1', 'd3c9', '48d3c1', '48d3c9',
                '49d3c2', '49d3cb')
    # Full byte/word rotations still update CF. Counts of 32 or 64 mask to zero.
    yield from ('c0c003', 'c0cd08', '66c1c810', '66c1c81f', 'c1c01f', 'c1c920', '48c1c940')
    # SHR byte [RDI],1 has implicit D0 and explicit C0 encodings.
    yield 'd02f'
    for count in (0, 1, 7, 8, 31, 32, 33, 255):
        for prefix in ('c02f', 'c0cc', '41c0ca'):
            yield f'{prefix}{count:02x}'
    # SHLD and SHRD with distinct and aliased inputs at width boundaries.
    for prefix, width in (('66', 16), ('', 32), ('48', 64)):
        for opcode in ('0fa4', '0fac'):
            for count in (0, 1, 7, width-1, width, width+1, 255):
                yield f'{prefix}{opcode}d0{count:02x}'
            yield f'{prefix}{opcode}c001'
    yield from ('450facd201', '48c1c901', '48c1c93f')
    # RIP-independent memory RMW with implicit one, CL and immediate counts.
    for prefix, bits in (('', 32), ('48', 64)):
        for group in (0, 1, 4, 5, 7):
            rm = f'{(group << 3) | 7:02x}'
            yield from (f'{prefix}d1{rm}', f'{prefix}d3{rm}', f'{prefix}c1{rm}{bits-1:02x}')
    # Narrow, unaligned indexed and zero-count RMW still require writable RAM.
    yield from ('66d127', '66d327', '66c12710', '42c144470103', '48c12740', 'c12f00',
                '4ad16c4701', '4ac144470103')


def excluded():
    # ADCX/ADOX memory, repeated prefixes and unqualified byte shifts.
    yield from ('660f38f607', 'f3480f38f607', '66660f38f6c1',
                'd22f', '66c02f01', '67c02f01', '64c02f01')
    # Other segments, based FS, 32-bit memory addresses and narrow POP.
    yield from ('65488b042520000000', '64488b07', '64c70701000000', '678b07', '665c')
    # Redundant mandatory prefix, narrow counts and address overrides.
    yield from ('f3f30fb8c1', '66f30fb8c1', '66f30fbcc1', '67f30fb807', '64f30fbc07')
    # A memory bit string can address a different word.
    yield from ('0fb317', '0fab17', '480fbb17', '660fabd0')
    yield from ('c4e278f317', '67c4e2e8f707', '64c4e2e8f507', 'f3c20800')
    # LOCK, address/segment overrides, unqualified word IMUL [RIP+disp],
    # and MULX with W=0 or with VEX.X extending a register operand.
    yield from ('f048831701', 'f0831f01', '671807', '67f627', '64480faf07',
                '6766f737', '64c4e2ebf607', '660faf0500000000', 'c4e27bf607', 'c4a2f3f6c1')
    # Rotate through carry, narrow memory rotates, address override, and
    # double shifts with CL or a memory destination remain checked.
    yield from ('d1d0', '48d3d8', '66c10703', '67d127', '0fa5d0', '0fadd0', '0fac1701')
