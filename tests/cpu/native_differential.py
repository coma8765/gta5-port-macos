"""Generate synthetic integer and SIMD instruction bodies for native_differential.cpp."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import REG, X86_OP_MEM, decoder, lower
from fex_regions_aot import TRANSFERS, Unsupported
from native_region import FLAGS, modified
import native_arithmetic_cases
import native_atomic_cases
import native_cache_cases
import native_conversion_cases
import native_endian_cases
import native_fma_cases
import native_fp_cases
import native_masked_cases
import native_packed_cases
import native_permute_cases
import native_scalar_cases
import native_shift_cases
import native_sqrt_cases
import native_sse_moves_cases
import native_sse_packed_cases
import native_sse_scalar_cases
import native_transfer_cases
import native_widen_cases

SSE_CASES = (native_sse_moves_cases, native_sse_packed_cases, native_sse_scalar_cases)
FP_CASES = (native_fp_cases, native_fma_cases, native_sqrt_cases, native_conversion_cases)


def crypto_forms():
    # Distinct, aliased and unaligned indexed memory round operands.
    for op in ('dc', 'dd', 'de', 'df'):
        yield from (f'c4e271{op}07', f'c4e279{op}07', f'c4a271{op}444701')
    yield from ('c4e279db07', 'c4a279db444701')
    yield from ('c4e271dcc2', 'c4e271ddc2', 'c4e271dcc0', 'c4e279ddc1', 'c4a3714444470111')
    for imm in ('00', '01', '10', '11', 'ee', 'ff'):
        yield from (f'c4e379dfc1{imm}', f'c4e379dfc0{imm}', f'c4e37144c2{imm}', f'c4e3714407{imm}')
    yield from ('c4e37144ca11', 'c4e37144d210', 'c4437944c101', 'c44379dfc11b')

    # Only the register forms where the VEX first input is also the
    # destination agree with the checked frontend's two-operand helper.
    for opcode in (0xde, 0xdf):
        for dst in range(16):
            # Include all-equal, both cross-bank directions and same-bank.
            rhs = dst ^ (0, 8, 1, 15)[dst % 4]
            vex = 0xe2 ^ ((dst & 8) << 4) ^ ((rhs & 8) << 2)
            ctrl = ((15-dst) << 3) | 1
            modrm = 0xc0 | ((dst & 7) << 3) | (rhs & 7)
            yield bytes((0xc4, vex, ctrl, opcode, modrm)).hex()


def check_vaes_exclusions():
    # Distinct first input (including a high-register mismatch),
    # address/segment overrides, L=1, W=1, noncanonical X and EVEX.
    for op in ('de', 'df'):
        for prefix, suffix in (('c4e271', 'c1'), ('c46279', 'c1'), ('c4e271', 'c0'),
                               ('67c4e279', 'c1'), ('64c4e279', '07'),
                               ('c4e27d', 'c1'), ('c4e2f9', 'c1'),
                               ('c4a279', 'c1'), ('62f27d08', 'c1')):
            raw = bytes.fromhex(prefix + op + suffix)
            insn = next(decoder.disasm(raw, 0x100000), None)
            if insn is None or insn.size != len(raw):
                raise ValueError('invalid synthetic exclusion: ' + raw.hex())
            try:
                lower(insn)
            except Unsupported:
                continue
            raise ValueError('unexpected native acceptance: ' + raw.hex())


def move_compare_forms():
    # Qword GPR transfers in both directions and unaligned memory.
    for op in ('6e', '7e'):
        for rm in ('c0', 'c2', '07', '4701'):
            yield f'c4e1f9{op}{rm}'
        yield f'c441f9{op}d3'
    for op in ('c5fa7e', 'c5f9d6', 'c5fb12'):
        for rm in ('07', '4701', '4500'):
            yield op + rm
    for prefix in ('c5f911', 'c5fd10', 'c5fd11', 'c4e17d10', 'c4e27918', 'c4e27d18'):
        for rm in ('07', '4701'):
            yield prefix + rm
        if prefix.startswith('c4'):
            yield 'c4a' + prefix[3:] + '444701'
    # Register aliases, high banks and ordered scalar comparison.
    for rm in ('c0', 'c1', 'c2'):
        yield from ('c5f157'+rm, 'c5f957'+rm, 'c5f2c2'+rm+'02', 'c5fac2'+rm+'02')
    yield from ('c4412957d3', 'c4412ac2d302', 'c5fd10c2', 'c5fd11c2')


def transfer_forms():
    for ctrl in ('79', '7d'):
        for opcode in ('59', '78', '18'):
            for source in ('c0', 'c2', '4701'):
                yield 'c4e2' + ctrl + opcode + source
    yield from ('c4e27d1907', 'c4427d59d3', 'c4a27d59444701')
    for selector in ('00', '01', 'fe', 'ff'):
        for op in ('c4e37917c8', 'c4e37917d2', 'c4e3f916c8', 'c4e37120c2',
                   'c5f1c4c2', 'c5f9c4c2', 'c4a37120444701', 'c4a37917544701',
                   'c4a37916544701', 'c4e37d19c0', 'c4e37d19c2', 'c4e37538c0',
                   'c4e37d38c2', 'c4e37518c2', 'c4e37518c0'):
            yield op + selector
    yield from ('c4e279dbc0', 'c4e279dbc1', 'c44279dbd3')


def add_and_bit_forms():
    for op in ('fc', 'fe'):
        # Destination is RHS, distinct, equal inputs, or high LHS.
        for rm in ('c0', 'c2', 'c9'):
            yield f'c5f5{op}{rm}'
        yield f'c4412d{op}d3'
    yield from ('48ff07', '48ff0f', '480fb3d0', '480fb3d2')


def packed_forms():
    # Split AVX banks, overlapping sources, unaligned loads and extended SIB.
    for op, prefixes in (('db', ('f1', 'f5')), ('ef', ('f1', 'f5')), ('55', ('f0', 'f4'))):
        for prefix in prefixes:
            for rm in ('c0', 'c1', 'c2', '4701'):
                yield 'c5' + prefix + op + rm
            yield f'c4a1{int(prefix, 16) & 0x7f:02x}{op}444701'
    yield from ('c5f9efc0', 'c5fdefc0', 'c4412ddbd3', 'c4412855d3', 'c4412c55d3')
    for prefix in ('79', '7d'):
        for rm in ('c0', 'c2', '4701'):
            yield 'c4e2' + prefix + '58' + rm
        yield 'c4a2' + prefix + '58444701'
    # The high six bits of the lane selector are ignored.
    for imm in ('00', '01', '02', '03', 'fc', 'ff'):
        for src in ('e37122c2', 'e379224701', '432922d3', 'a37122444701'):
            yield 'c4' + src + imm


def packed_lane_forms():
    # Both widths, old destination as RHS, equal inputs and high registers.
    for width in (0, 4):
        for op in ('76', 'fa', 'eb'):
            for rm in ('c0', 'c1', 'c2'):
                yield f'c5{0xf1+width:02x}{op}{rm}'
            yield f'c441{0x29+width:02x}{op}d3'
            if op == 'eb' or (op == 'fa' and width):
                yield f'c5{0xf1+width:02x}{op}4701'
                yield f'c4a1{0x71+width:02x}{op}444701'
        # Replication, reversal, identity and crossing source pairs.
        for imm in ('00', '1b', '4e', 'e4', 'ff'):
            for rm in ('c0', 'c2'):
                yield f'c5{0xf9+width:02x}70{rm}{imm}'
                yield f'c5{0xf0+width:02x}c6{rm}{imm}'
            if width:
                yield f'c4a17d70444701{imm}'
            yield f'c4a1{0x70+width:02x}c6444701{imm}'
        # The selector's high nibble picks any mask, including destination
        # and either source. The low nibble must have no effect.
        for mask in ('00', '10', '20', '30', '3f', 'ff'):
            for rm in ('c0', 'c2', '4701'):
                yield f'c4e3{0x71+width:02x}4a{rm}{mask}'
            yield f'c4a3{0x71+width:02x}4a444701{mask}'
    for imm in ('00', '01', '02', '03', 'fc', 'ff'):
        yield 'c4e37916c2' + imm
        yield 'c4437916d3' + imm


def forms():
    # Also execute these exact register-only forms at RX page boundaries.
    yield from ('c5fa2cc1', 'ffc8', '01d0')
    # VEX2/VEX3, destination alias, register and unaligned memory sources.
    for op in ('58', '5c', '59', '5e', '51'):
        for prefix in ('c5f2', 'c5fa', 'c4e172'):
            for rm in ('c0', 'c2', '07'):
                yield prefix + op + rm
    # Same-destination divide with disp32 and aliasing FMA addends.
    yield from ('c5fa5e8504000000', 'c4e271adc1', 'c4e271ad4701')
    for op in ('c4e271a9', 'c4e271ad', 'c5f82e', 'c5f22a', 'c5fa2c', 'c5f96e', 'c5f97e'):
        for rm in ('c0', 'c2', '07'):
            yield op + rm
    yield from '''c5f057c2 c5f057c1 c5f057c0 c5f857c0 c4e37121c252 c4e3712107f0
        c4e37121c0df c4e371210700 c5f2594500 c4a172590447 c4e271a94701
        c4411259d1 c5b22a47fc c5fa2c47fc c5f82e47fc'''.split()

    # Packed arithmetic, conversions, both move directions, split YMM banks.
    for op in ('58', '59', '5c'):
        for prefix in ('c5f0', 'c5f8', 'c4e170', 'c4a170'):
            for rm in (('0447', '444701') if prefix == 'c4a170' else ('c2', 'c0', '07')):
                yield prefix + op + rm
    for op in ('c5fa6f', 'c5fa7f', 'c5fe6f', 'c5fe7f', 'c5fc10', 'c5fc11'):
        for rm in ('07', '4701', 'c0', 'c2'):
            yield op + rm
    for op in ('7a6f', '7a7f', '7e6f', '7e7f', '7c10', '7c11'):
        yield 'c4a1' + op + '0447'
        yield 'c4a1' + op + '444701'
    for prefix in ('c5f8', 'c5f9', 'c4e178', 'c4e179'):
        for rm in ('c0', 'c2'):
            yield prefix + '5b' + rm

    # Truncation into 64-bit GPRs and scalar double multiplication.
    # Include aliased sources, extended registers and unaligned loads.
    for opcode in ('c4e1fa2c', 'c5f359'):
        for rm in ('c0', 'c1', 'c2', '07', '4701'):
            yield opcode + rm
    yield from ('c441fa2cd3', 'c4412b59d3', 'c4a17359444701')

    # 64-bit integer sources, destructive scalar conversions, min/max and
    # corrected double-precision FMA with aliases and unaligned memory.
    for opcode in ('c4e1f22a', 'c4e1f32a', 'c5f32a', 'c5fb2c', 'c4e1fb2c',
                   'c5f25d', 'c5f25f', 'c4e2f1a9'):
        for rm in ('c0', 'c2', '07', '4701'):
            yield opcode + rm
    for rm in ('c0', 'c1', 'c2'):
        yield from ('c5f25a'+rm, 'c5f35a'+rm, 'c5f2c2'+rm+'01')
        for op in ('0a', '0b'):
            for mode in (0, 1, 2, 3, 4, 9, 15):
                yield f'c4e371{op}{rm}{mode:02x}'

    # IMUL, partial registers, INC/DEC, sign extension, IDIV, all SET/CMOV
    # conditions, shifts with masked counts, count one and CL.
    yield from '''486bd2ff 4869d201000080 486b0721 0faf07 4d0fafc8 660faf07
        66b80a00 6689ce 6683f8ff 0fb7c1 480fbfc1 66410fbec6 0fb707 668b07
        668907 66c707fffe 663907 663b07 66813f0180 664101c1 664129c1
        664131c1 664121c1 664109c1 664185c1 41ffc1 41ffc9 48ffc0 48ffc9
        66ffc1 66ffc8 fec0 fec9 40fec5 40feca 99 4899 4898 49f7fa 48f73f
        f7f9 f73f f7f8 48f7f8'''.split()
    # Signed immediates, stack-relative sources, aliased source/destination,
    # indirect branches through a register or a checked memory slot.
    yield from '''6a80 6a7f 68ffffff7f 6800000080 54 ff37 ff3424 ff7424f8
        ffe0 ffd0 ff27 ff17 ff2424 ff1424 ff5424f8 c3'''.split()
    # RIP-relative target slots use the synthetic data buffer's offset 36.
    yield from ('ff25', 'ff15', 'ff35')
    # DIV refunds zero divisors and overflows before writing either output.
    yield from """f6f1 f6f3 f637 f7f1 f7f3 f737 0fb6c4 0fb6d5 0fb6d6 0fb6c7
        660fb6cc 83d000 83d0ff 11d0 11c0 1307 98 660f1f440000 0f1f00""".split()
    # ADC sign extension (including implicit RAX), SBB directions and aliases.
    yield from ('4983d080', '4883d0ff', '4981d0ffffff7f', '481500000080',
                '19c0', '4519c8', '451bc1', '1bc9')
    # No-op encodings do not access the nominal RAM operand. LZCNT
    # covers zero, overlapping registers, high GPRs and unaligned loads.
    yield from ('6690', '666690', '0f1fc0', '2e660f1f4701')
    yield from ('400f1fc0', '410f1f00', '66430f1f440080', '4f0f1f042501000000',
                '66'*5 + '2e4b0f1f843701000000')
    for n in range(1, 7):
        yield '66'*n + '2e0f1f843701000000'
    for prefix in ('66f3', 'f366', 'f3', 'f348'):
        for rm in ('c0', 'c1', '4701'):
            yield prefix + '0fbd' + rm
    yield from ('f3450fbdd2', 'f34d0fbdd2', 'f3410fbdc1', 'f34a0fbd444701')
    yield from ('c4a268f7444701', 'c4a268f7544701', 'c4e268f7442401')
    # Non-atomic RMW with register and sign-extended immediate sources.
    yield from """010f 66010f 48010f 290f 48290f 2007 0807 3007 800f80
        8307ff 486307 f7d0 f7d8 48f7d0 48f7d8 66f7d0 66f7d8 f6d0 f6d8""".split()
    # Legacy high bytes, both alias directions, and identical ModRM under REX.
    yield from ('84e0', '84f5', '08e0', '0ae0', '08ef', '0afe', '08e4',
                'f6d4', 'f6d5', 'f6d6', 'f6d7', '4084e0', '4008e0', '400ae0',
                '40f6d4', '4584e0', '4d08e0', '450ae0', '49f6d4')
    # VEX GPR shifts and logic, including source and count aliases.
    for mode in (0, 1, 2, 3, 0x81, 0x82, 0x83):
        for rm in ('c0', 'c1', 'd1', '4701'):
            yield f'c4e2{0x68 | mode:02x}f7{rm}'
        yield f'c442{0x30 | mode:02x}f7d8'
        if mode:
            yield f'c4a2{0x68 | mode:02x}f70447'
    for width in (0, 128):
        for rm in ('c0', 'c1', 'd1', '07', '4701'):
            yield f'c4e2{0x68 | width:02x}f2{rm}'
        for rm in ('c0', 'c1', '4701'):
            for imm in ('00', '1f', '20', 'ff'):
                yield f'c4e3{0x7b | width:02x}f0{rm}{imm}'
    yield from ('c4e269f705', 'c4e2eaf705', 'c4e26bf705', 'c4e268f205')
    for prefix in ('66', '', '48'):
        yield from (prefix+'0fa3d0', prefix+'0fbae0ff')
    for cc in range(16):
        yield from (f'0f{144+cc:02x}c0', f'0f{144+cc:02x}07', f'410f{64+cc:02x}c1',
                    f'480f{64+cc:02x}07', f'660f{64+cc:02x}07')
    for group in (4, 5, 7):
        for prefix in ('c0', '66c1'):
            rm = f'{0xc0 + group*8:02x}'
            for n in (0, 1, 2, 7, 8, 9, 15, 16, 17, 31, 32, 33, 255):
                yield f'{prefix}{rm}{n:02x}'
        for prefix in ('d0', '66d1', 'd2', '66d3'):
            yield f'{prefix}{0xc0 + group*8:02x}'
    for group in (4, 5, 7):
        for rex in ('41', '49'):
            rm = f'{0xc1 + group*8:02x}'
            for n in (0, 1, 2, 31, 32, 63, 64, 255):
                yield f'{rex}c1{rm}{n:02x}'
            yield from (f'{rex}d1{rm}', f'{rex}d3{rm}')

    yield from move_compare_forms()
    yield from packed_forms()
    yield from packed_lane_forms()
    yield from crypto_forms()
    # Distinct high destination and high second source, first source in xmm0.
    yield from ('c4417a5dc1', 'c4417a5fc1')
    # XOR CL,AH and XOR AL,AH. The same ModRM with REX reads SPL or R12B.
    yield from ('30e1', '30e0', '4030e1', '4030e0', '4430e1')
    yield from add_and_bit_forms()
    yield from transfer_forms()
    yield from native_packed_cases.forms()
    yield from native_arithmetic_cases.forms()
    yield from native_shift_cases.forms()
    yield from native_widen_cases.forms()
    yield from native_scalar_cases.forms()
    for family in FP_CASES:
        yield from family.forms()
    yield from native_permute_cases.forms()
    yield from native_transfer_cases.forms()
    yield from native_masked_cases.forms()
    yield from native_atomic_cases.forms()
    yield from native_cache_cases.forms()
    yield from native_endian_cases.forms()
    for family in SSE_CASES:
        yield from family.forms()
    yield from native_scalar_cases.integer_forms()


def check_rex_nop_exclusions():
    # Capstone also names nonzero extensions and redundant REX forms NOP.
    longest = '66'*5 + '2e4b0f1f843701000000'
    invalid = ['410f1f%02x' % (ext << 3) for ext in range(1, 8)]
    invalid += ['40410f1f00', '41660f1f00', '4090', '66' + longest]
    invalid += [longest[:n] for n in range(2, len(longest), 2)]
    for encoded in invalid:
        insn = next(decoder.disasm(bytes.fromhex(encoded), 0x100000, 1), None)
        if insn is None:
            continue
        try:
            lower(insn)
        except Unsupported:
            continue
        raise ValueError('unexpected native NOP: ' + encoded)


def generate(encodings=None):
    check_rex_nop_exclusions()
    check_vaes_exclusions()
    for encoded in (*native_packed_cases.excluded(), *(e for family in FP_CASES + SSE_CASES for e in family.excluded()),
                    *native_permute_cases.excluded(), *native_transfer_cases.excluded(),
                    *native_atomic_cases.excluded(), *native_cache_cases.excluded(), *native_endian_cases.excluded(),
                    *native_masked_cases.excluded(), *native_arithmetic_cases.excluded(),
                    *native_shift_cases.excluded(), *native_widen_cases.excluded(), *native_scalar_cases.excluded(),
                    '0f38cbca', '0f38ccca', '0f38cdca',
                    'c4e2f9dbc0', 'c4a279dbc1', 'c4e2f9dc07', 'c4e3f944c211', '67c4e27d5907', '64c4e3791717ff'):
        i = next(decoder.disasm(bytes.fromhex(encoded), 0x100000))
        try:
            lower(i)
        except Unsupported:
            continue
        raise ValueError('unexpected instruction acceptance: ' + encoded)
    fp_forms = {e for family in FP_CASES for e in family.forms()}
    legacy = {e for family in SSE_CASES for e in family.forms()}
    integer = set(native_scalar_cases.integer_forms())
    yield 'static const Op ops[] = {'
    for j, encoded in enumerate(forms() if encodings is None else encodings):
        raw = bytes.fromhex(encoded)
        pc = 0x100000 + j*32
        if encoded in ('ff25', 'ff15', 'ff35', '0faf05', '480faf05', 'f00fb10d', '870d',
                       'c4e269f705', 'c4e2eaf705', 'c4e26bf705', 'c4e268f205'):
            raw += (0x200000 + 36 - (pc + len(raw) + 4)).to_bytes(4, 'little')
        insn = next(decoder.disasm(raw, pc))
        body, edges, cc = lower(insn)
        # Independent decoder check of each regional exit map. Capstone
        # also marks undefined DIV flags and some read-only operands.
        writes = {insn.reg_name(r) for r in insn.regs_access()[1]}
        effects = modified(insn, body)
        for name in writes:
            if name in REG and not effects & (1 << REG[name]):
                if insn.mnemonic not in ('test', 'cwd', 'cdq', 'cqo'):
                    raise ValueError(f'{encoded} missing regional write to {name}')
        if writes & {'eflags', 'rflags'} and not effects & FLAGS and insn.mnemonic not in ('div', 'idiv'):
            raise ValueError(f'{encoded} missing regional flag write')
        indirect = insn.mnemonic in TRANSFERS
        expected = [] if indirect else [insn.address + len(raw)]
        if insn.size != len(raw) or cc is not None or edges != expected:
            raise ValueError(encoded)
        yield f'    {{"{insn.mnemonic} {insn.op_str}", [](Model& m) {{'
        yield from ('        ' + line for line in native_scalar_cases.undefined_flags(insn))
        yield from ('        ' + line for line in body)
        if indirect:
            yield '        m.next = target;'
        yield '        m.ok = true;'
        flags = ', '.join(str(v).lower() for v in (indirect, encoded in fp_forms, encoded in legacy, encoded in integer))
        width = offset = 0
        if encoded in integer:
            for arg in insn.operands:
                if arg.type != X86_OP_MEM or insn.reg_name(arg.mem.base) != 'rdi':
                    continue
                # The integer fixture seeds RSI and R8 to two.
                mem = arg.mem
                if mem.index and insn.reg_name(mem.index) not in ('rsi', 'r8'):
                    raise ValueError('unseeded scalar index ' + encoded)
                offset = mem.disp + (2 * mem.scale if mem.index else 0)
                if insn.mnemonic in ('mul', 'neg', 'tzcnt', 'sar', 'shr'):
                    width = arg.size
        yield '    }, {' + ','.join(map(str, raw)) + '}, ' + f'{len(raw)}, {flags}, {width}, {offset}}},'
    yield '};'


if __name__ == '__main__':
    Path(sys.argv[1]).write_text('\n'.join(generate()) + '\n')
