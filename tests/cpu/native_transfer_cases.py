"""Synthetic VEX moves, broadcasts, extracts and inserts."""


def forms():
    # Snapshot both halves before overwriting a register source. VMOVDDUP
    # reads only m64 for XMM but the full m256 for YMM.
    yield from ('c5fb12c2', 'c5fb12c0', 'c5ff12c0', 'c4417f12d3',
                'c4e17b1207', 'c4a17b12444701', 'c4e17f124701', 'c5f877')
    # Both XMM copy directions. Exercise all four VMOVQ memory opcodes
    # with a SIB and with VEX.X extending an index register.
    yield from ('c5fa7ec0', 'c5fa7ec2', 'c5f9d6c2', 'c44179d6d3')
    for op in ('7a7e', '79d6', 'f96e', 'f97e'):
        yield 'c4e1' + op + '0424'
        yield 'c421' + op + '444701'
    # X is ignored without a SIB and W is ignored by the XMM forms.
    yield from ('c4a17a7e07', 'c4a179d607', 'c4e1fa7e07', 'c4e1f9d607', 'c4e17a7e0427')

    # VMOVLPD accepts both XMM0 (vvvv=1111) and a distinct merge source.
    # Include the reversed register encoding of three-operand VMOVSS/SD.
    yield from ('c5f91207', 'c5f11207', 'c5f81207', 'c5f01207')
    for pp in (0, 1):
        yield f'c5{0xf0+pp:02x}1607'
        yield f'c4a1{0x70+pp:02x}16444701'
        yield f'c5{0xf8+pp:02x}1707'
        yield f'c4a1{0x78+pp:02x}17444701'
        for operands in ('10c0', '10c2', '11c2', '11c8'):
            yield f'c5{0xf2+pp:02x}{operands}'

    for ctrl in ('79', '7d'):
        for rm in ('c0', 'c2', '4701'):
            yield 'c4e2' + ctrl + '79' + rm
        yield 'c4a2' + ctrl + '79444701'
    for op in ('1a', '5a'):
        yield 'c4e27d' + op + '4701'
        yield 'c4227d' + op + '444701'
    # At RDI = data + 36 and R8 = 2, both scaled accesses end at byte
    # 127. Use XMM15's high qword for the store and both banks of YMM15
    # for the broadcast.
    yield from ('c42179177cc744', 'c4227d1a7cc73c')

    # VPEXTRW reverses the ModRM fields between the two opcode maps.
    for lane in range(8):
        yield f'c5f9c5c2{lane:02x}'
        yield f'c4e37915c2{lane + 248:02x}'
    yield from ('c4e3791507ff', 'c4a3791544470100', 'c44179c5d306')
    yield 'c443a922d3ff'  # VPINSRQ xmm10, xmm10, r11, 255
    for imm in ('00', '01', 'fe', 'ff'):
        yield 'c4e3f122c2' + imm
        yield 'c4e3f92207' + imm
        yield 'c4a3f122444701' + imm
    # Memory extracts write just the selected bank. Aliased memory
    # inserts preserve the opposite bank of the first YMM input.
    for op in ('18', '38'):
        yield 'c4e375' + op + '0700'
        yield 'c4e37d' + op + '4701ff'
        yield 'c4a375' + op + '444701fe'
    for op in ('19', '39'):
        yield 'c4e37d' + op + '0700'
        yield 'c4237d' + op + '544701ff'
    # VEXTRACTF128 selects by bit 0 alone. Keep the same unaligned address
    # and YMM15 source for both halves, then alias the XMM15 destination.
    for imm in ('01', 'fe'):
        yield 'c4637d197f01' + imm
        yield 'c4437d19ff' + imm


def excluded():
    # Noncanonical X bit, scalar L=1, unsupported W, VZEROALL and address
    # or segment overrides must stay on the checked path.
    yield from ('c4a17a7ec2', 'c4a27979c1', 'c5fe10c2', 'c4e1f91307',
                'c5fc77', '67c5f11207', '64c5f11607', '67c4e375380701',
                '64c4e3f1220701')
