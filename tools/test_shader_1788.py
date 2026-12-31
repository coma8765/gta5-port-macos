"""Generated formatted reads, SDWA, predicates and arithmetic. No Metal device."""
import argparse
from pathlib import Path

from test_shader_1660 import program
from test_shader_1662 import END, VCC, mov, sdwa, select, sop2
from test_shader_1689 import check


def run(probe):
    def vertex(name, body, *args, **kwargs):
        check(probe, name, program(list(body)), *args, primitive=True, **kwargs)

    def pixel(name, body, *args, **kwargs):
        check(probe, name, (*mov(1, 0x80000000), *body, *END), *args, **kwargs)

    # v5 is both the index and the first destination. All components use
    # the original value, and an outstanding load must block the export.
    wait = 0xBF8C3F70
    for width, opcode in [(2, 0xE0042004), (3, 0xE0082004)]:
        vertex(f'load{width}', [opcode, 0x80030505, wait],
               contains=[f'word56_{n} = id < shape0.y ? data0[id * shape0.x + {n+1}u] : 0u;'
                         for n in range(width)], absent=[f'word56_{width}'])
        vertex(f'pending{width}', [opcode, 0x80030505], 'Exp')
        vertex(f'offset{width}', [opcode, 0x08030505, wait],
               'unproven formatted buffer scalar offset at byte 56')

    vertex('vcc-offset', [0xE0082004, 0x6A030505, wait],
           'unproven formatted buffer VCC offset at byte 56')
    vertex('upper', [0x7E0A02F9, 0x00050605], contains=['((id >> 16u) & 65535u)'])
    vertex('low-byte', [0x7E0A02F9, 0x00000605], contains=['((id >> 0u) & 255u)'])
    vertex('partial-destination', [0x7E0A02F9, 0x00050505], 'VMovB32')
    vertex('sign-extension', [0x7E0A02F9, 0x000D0605], 'VMovB32')
    vertex('unsigned', [*sdwa(0xC1, 5, 8, 0x06060000), *select(VCC)], contains=['(id < inst)'])
    vertex('float', [*sdwa(3, 242, 5, 0x06860000, 24), *select(24)],
           contains=['rdna_compare(1065353216u, id, 3u)'])
    vertex('odd-pair', sdwa(0xC6, 5, 8, 0x06060000, 25), 'VCmpGeU32')

    # Both forms overwrite v5 and publish a new mask. The first also
    # replaces the carry-in VCC pair, the second reads a named pair.
    vertex('carry-vcc', [*sdwa(0xC6, 5, 8, 0x06060000), 0x500A0A81, *select(VCC)],
           contains=['r0 = 1u + id;', 'r1 = r0 + ((id >= inst) ? 1u : 0u);',
                     'r0 < 1u || r1 < r0'])
    carry_pair = [0xD5286A05, 128 | 261 << 9 | 24 << 18]
    vertex('carry-pair', [*sdwa(0xC3, 5, 8, 0x06060000, 24), *carry_pair, *select(VCC)],
           contains=['r1 = r0 + ((id <= inst) ? 1u : 0u);', 'r0 < 0u || r1 < r0'])
    vertex('undefined-carry', carry_pair, 'VAddcU32')
    vertex('undefined-vcc', [0x500A0A81], 'VAddcU32')

    vertex('minimum', [0x1E0A1105], contains=['fmin(as_type<float>(id), as_type<float>(inst))'])
    vertex('maximum', [0x200A1105], contains=['fmax(as_type<float>(id), as_type<float>(inst))'])
    vertex('signed-convert', [0x7E0A1105], contains=['isnan(as_type<float>(id)) ? 0u',
                                                    '0x80000000u', '0x7fffffffu'])
    pixel('carry', [*sdwa(6, 1, 242, 0x86060000), 0x50000281, *select(VCC)],
          contains=['p16 = 1u + r0;', 'r16 = p16 + ((p8) ? 1u : 0u);', 'p16 < 1u || r16 < p16'])
    pixel('carry-sgpr', [*sdwa(6, 1, 242, 0x86060000, 24),
                         0xD5286A00, 128 | 257 << 9 | 24 << 18, *select(VCC)],
          contains=['p16 = 0u + r0;', 'r16 = p16 + ((p8) ? 1u : 0u);', 'p16 < 0u || r16 < p16'])
    pixel('missing-carry', [0x50000281], 'VAddcU32')
    # Even uniform comparisons cannot prove the branch flag after inversion.
    uniform = sdwa(3, 128, 128, 0x86860000)
    nor = [*uniform, *sdwa(3, 128, 128, 0x86860000, 24), sop2(27, VCC, VCC, 24)]
    pixel('nor', [*nor, *select(VCC)], contains=['p24 = !(p8 || p16);', '(p24) ? 1u : 0u'])
    pixel('nor-wave', [*nor, 0xBF860001, 0x7E000280], 'SCbranchVccz')

    # Compare the raw bits of negative zero. ABS precedes NEG and neither
    # modifier may affect the other source, integer comparisons or selectors.
    for op, flags, expr in [
        (6, 0x86260000, '(r0 & 0x7fffffffu), 1065353216u'),
        (1, 0x86360000, '((r0 & 0x7fffffffu) ^ 0x80000000u), 1065353216u'),
        (4, 0xB6060000, 'r0, ((1065353216u & 0x7fffffffu) ^ 0x80000000u)'),
    ]:
        pixel(f'fp{op}', [*sdwa(op, 1, 242, flags, 24), *select(24)],
              contains=[f'rdna_compare({expr}, {op}u)', '(p8) ? 1u : 0u'])
    pixel('integer-mod', sdwa(0xC6, 1, 128, 0x86260000), 'VCmpGeU32')
    pixel('subword', sdwa(6, 1, 242, 0x86250000), 'VCmpGeF32')
    pixel('reciprocal', [0x7E0054F9, 0x00260601], contains=['1.0f / abs(as_type<float>(r0))'])
    pixel('reciprocal-flag', [0x7E005701], contains=['1.0f / as_type<float>(r0)'])
    pixel('rcp-flag-mod', [0x7E0056F9, 0x00260601], 'VRcpIflagF32')
    for n in range(4):
        pixel(f'byte{n}', [0x7E002301 + n*512], contains=[f'float((r0 >> {8*n}u) & 255u)'])
    pixel('min', [0x26000280], contains=['min(0u, r0)'])
    pixel('max', [0x24000280], contains=['max(as_type<int>(0u), as_type<int>(r0))'])
    pixel('add3', [0xD76D0000, 257 | 129 << 9 | 257 << 18], contains=['r0 + 1u + r0'])
    pixel('add-shift', [0xD7470000, 257 | 129 << 9 | 161 << 18],
          contains=['(r0 + 1u) << (33u & 31u)'])
    pixel('add3-undefined', [0xD76D0000, 257 | 129 << 9 | VCC << 18], 'VAdd3U32')
    # v1 contains an input and receives the high product. A nonzero 64-bit
    # addend would require two more additions and an actual output carry.
    product = 257 | 257 << 9 | 128 << 18
    pixel('wide', [0xD5766A00, product, *select(VCC)],
          contains=['r8 = r0 * r0;', 'mulhi(r0, r0)', '(false) ? 1u : 0u'])
    pixel('wide-addend', [0xD5766A00, product | 1 << 18], 'VMadU64U32')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', type=Path, required=True)
    run(parser.parse_args().probe)
