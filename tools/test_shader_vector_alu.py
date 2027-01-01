"""Generated direct graphics translation controls. No device or capture required."""
import argparse
import re
import subprocess

from test_shader_1660 import LOAD_WAIT, mov, program, sop
from test_shader_1662 import END, VCC, compare, restore, save
from test_shader_1666 import vop3
from test_shader_1689 import check


def check_lane_spills(vertex):
    # A completed four-word scalar load. The selectors below denote identical
    # slots in wave32 and wave64. check() requires both translations to pass.
    load = [0xF4280304, 0xFA000000]
    ready = load + [LOAD_WAIT]

    def store(src, lane, reg=25):
        return list(vop3(0x361, reg, src, 128+lane))

    def reload(dst, lane, reg=25):
        return list(vop3(0x360, dst, 256+reg, 128+lane))

    # Reuse a source SGPR, restore out of order and overwrite the scratch VGPR.
    # Each reload must return its own original loaded word.
    for lo, hi in ((0, 2), (1, 7), (4, 31)):
        body = ready + store(12, lo) + store(13, hi) + [mov(12, 128)]
        body += reload(12, hi) + reload(13, lo) + [0x7E0A020C, 0x7E10020D, 0x7E320280]
        vertex('lane-pair', body, contains=['uint r0 = b0[1];', 'uint r1 = b0[0];'],
               absent=['simd_shuffle', 'simd_broadcast'])

    put, get = store(12, 1), reload(12, 1)
    saved = ready + put
    write, read = 'VWritelaneB32', 'VReadlaneB32'
    vertex('lane-in-place', saved + get + [0x7E0A020C], contains=['uint r0 = b0[0];'])
    vertex('lane-pending', load + put + [LOAD_WAIT] + get, write)
    vertex('lane-dst-pending', saved + load + get + [LOAD_WAIT], read)
    vertex('lane-unknown', store(4, 1) + get, write)
    vertex('lane-live-vgpr', ready + store(12, 1, 5), write)
    vertex('lane-wrong-slot', saved + reload(12, 2), read)
    vertex('lane-wrong-register', saved + reload(12, 1, 24), read)
    vertex('lane-width-write', ready + store(12, 33) + get, write)
    vertex('lane-width-read', saved + reload(12, 33), read)
    vertex('lane-dynamic', saved + list(vop3(0x360, 12, 281, 13)), read)
    vertex('lane-double-write', saved + store(13, 1) + get, write)
    vertex('lane-double-read', saved + get + get, read)
    vertex('lane-unpaired', saved, 'Exp')
    vertex('lane-ordinary', saved + [0x7E0A0319] + get, 'VMovB32')
    vertex('lane-after-reload', saved + get + [0x7E0A0319], 'VMovB32')
    vertex('lane-clobber', saved + [0x7E320280] + get, 'VMovB32')
    product = [0xD5766A18, 261 | 264 << 9 | 128 << 18]  # high result in v25
    vertex('lane-high-clobber', saved + product + get, 'VMadU64U32')
    xy = [0xE0042000, 0x80021805]  # v24:v25
    vertex('lane-vector-control', ready + xy + [0xBF8C3F70])
    vertex('lane-vector-overlap', saved + xy + [0xBF8C3F70] + get, 'BufferLoadFormatXy')
    vertex('lane-vector-pending', ready + xy + put + [0xBF8C3F70] + get, write)
    vertex('lane-width-alias', saved + store(13, 33) + get, write)
    vertex('lane-dynamic-write', saved + list(vop3(0x361, 25, 12, 13)) + get, write)
    arm = [compare(0xC2, 128, 5), save(24, VCC)]
    vertex('lane-conditional-write', ready + arm + put + [restore(24)] + get, write)
    vertex('lane-conditional-read', saved + arm + get + [restore(24)], read)
    vertex('lane-arm-clobber', saved + arm + [0x7E320280, restore(24)] + get, 'VMovB32')


def run(probe):
    def pixel(name, body, *args, **kwargs):
        return check(probe, name, [0x7E000281, 0x7E020282, *body, *END], *args, **kwargs)

    def vertex(name, body, *args, **kwargs):
        return check(probe, name, program(body), *args, primitive=True, **kwargs)

    check_lane_spills(vertex)

    # Both writes alias src0. The inactive path must retain that same input.
    pixel('or', [compare(0xC2, 128, 0), save(6, VCC), 0x38000300, restore(6)],
          contains=['uint r16 = r0 | r4;', 'p8 ? r16 : r0;'])
    vertex('or', [compare(0xC2, 128, 5), save(24, VCC), 0xBF880001, 0x380A1105, restore(24)],
           contains=['uint r0 = id | inst;', '? r0 : id;'])
    pixel('or-undefined', [0x38003D00], 'VOrB32')
    vertex('or-undefined', [0x380A111E], 'VOrB32')
    vertex('or-scalar', [0x380A1081], 'VOrB32')

    low = [mov(VCC, 255), 0x80000001]
    xor = 0x3A00006A
    pixel('xor', [*low, xor], contains=['uint r16 = 2147483649u ^ r0;'])
    pixel('xor-undefined', [xor], 'VXorB32')
    pixel('xor-high', [*low, xor + 1], 'VXorB32')
    pixel('xor-stale', [*low, compare(0xC2, 128, 0), xor], 'VXorB32')
    pixel('xor-undefined-vector', [*low, xor | 30 << 9], 'VXorB32')

    # Compile the actual emitted expressions as host C++ and check DWORD results.
    source = """using uint = unsigned;
constexpr uint max(uint a, uint b) { return a > b ? a : b; }
constexpr uint id = 0x80000003u, inst = 0x7ffffffcu;
constexpr uint r0 = id, r4 = inst;
"""

    def evaluate(out, dst, expected):
        nonlocal source
        expr = re.search(rf'uint {dst} = ([^;]+);', out)[1]
        source += f'static_assert(({expr}) == {expected}u);\n'

    for op, name, result in [(0x14A, 'VBfiB32', 0xFFFFFFF9), (0x371, 'VAndOrB32', 0xFFFFFFFD)]:
        mask = 0x80000005
        out = vertex(name, [*vop3(op, 5, 255, 261, 264), mask])
        evaluate(out, 'r0', result)
        vertex(name + '-missing', [*vop3(op, 5, 255, 261, 286), mask], name)
    for n in (0, 8, 31, 32, 63):
        out = vertex('shift', list(vop3(0x36F, 5, 261, 128+n, 264)))
        evaluate(out, 'r0', ((0x80000003 << (n & 31)) | 0x7FFFFFFC) & 0xFFFFFFFF)
    vertex('shift-missing', list(vop3(0x36F, 5, 286, 136, 264)), 'VLshlOrB32')

    # gpu.shader_1692 checks the shared helper on all faces and Z/Y/X ties.
    for component, name in enumerate(('VCubeidF32', 'VCubescF32', 'VCubetcF32')):
        op = 0x144 + component
        vertex(name, list(vop3(op, 5, 261, 264, 261)),
               contains=['inline uint rdna_cube(', f'rdna_cube(id, inst, id, {component}u)'])
        vertex(name + '-missing', list(vop3(op, 5, 261, 286, 261)), name)
    # Vertex ID is available locally, but its value in a different lane is unknown.
    vertex('readlane', list(vop3(0x360, 24, 261, 129)), 'VReadlaneB32')

    for b in (129, 257):
        out = pixel('max3', vop3(0x156, 0, 256, b, 257))
        evaluate(out, 'r8', 0x80000003)
    pixel('max3-missing', vop3(0x156, 0, 256, 129, 286), 'VMax3U32')

    op, args = vop3(0x362, 0, 256, 194)
    out = pixel('scale', [op | 0x100, args], contains=['rdna_ldexp_abs(r0, -2)'])
    pixel('scale-no-abs', [op, args], 'VLdexpF32')
    pixel('scale-register', [op | 0x100, 256 | 257 << 9], 'VLdexpF32')
    helper = re.search(r'inline uint rdna_ldexp_abs.*?\n}', out, re.S)[0]
    source += helper.replace('inline ', 'constexpr ') + '\n'
    for bits, shift, expected in [
            (0xBFC00000, -2, 0x3EC00000), (0x80000000, 1, 0), (1, 64, 0),
            (0x00800000, -1, 0), (0x7F7FFFFF, 1, 0x7F800000),
            (0xFF800000, -2, 0x7F800000), (0xFF800001, -2, 0x7FC00001)]:
        source += f'static_assert(rdna_ldexp_abs({bits}u, {shift}) == {expected}u);\n'

    # Setup allocation and interpolation M0 values are not relative indices.
    rel, m0 = 'VMovrelsB32', 124
    alias = 0x7E0A8705  # v5 <- v[5 + M0]
    vertex('relative-allocation', [alias], rel)
    pixel('relative-interpolation', [mov(m0, 12), 0x7E008700], rel)
    evaluate(vertex('relative-alias', [mov(m0, 128), alias]), 'r0', 0x80000003)
    evaluate(vertex('relative-offset', [mov(m0, 255), 3, alias]), 'r0', 0x7FFFFFFC)
    evaluate(pixel('relative-offset', [mov(m0, 129), 0x7E008700]), 'r12', 0x7FFFFFFC)
    vertex('relative-overflow', [mov(m0, 255), 0xFFFFFFFF, alias], rel)
    vertex('relative-end', [mov(m0, 255), 251, alias], rel)
    vertex('relative-hole', [mov(m0, 129), alias], rel)
    vertex('relative-unused', [mov(m0, 128)], 'SEndpgm')
    pixel('relative-unused', [mov(m0, 128)], 'SEndpgm')
    vertex('relative-overwritten', [mov(m0, 128), mov(m0, 129), alias], 'SMovB32')
    vertex('relative-redefined', [mov(m0, 128), alias, mov(m0, 129), alias], rel)
    vertex('relative-last', [0x7FFE0308, mov(m0, 255), 250, alias], contains=['uint r1 = r0;'])
    vertex('relative-unbounded', [mov(m0, 8), alias], 'SMovB32')
    vertex('relative-pending', [mov(m0, 128), 0xE0042000, 0x80021805, 0x7E0A8718,
                                0xBF8C3F70], rel)
    arm = [compare(0xC2, 128, 5), save(24, VCC)]
    vertex('relative-join', [mov(m0, 131), *arm, alias, restore(24)],
           contains=['uint r0 = inst;', '? r0 : id;'])
    vertex('relative-partial', [mov(m0, 129), *arm, 0x7E0C0281, restore(24), alias], rel)
    vertex('relative-guarded-index', [mov(m0, 128), *arm, mov(m0, 131), restore(24), alias],
           'SMovB32')

    # Runtime load masked to [0,1]. Reuse the SGPR and alias the first choice.
    load = [0xF4280304, 0xFA000000, LOAD_WAIT]
    bounded = [*load, sop(0x87000000, 12, 12, 129), mov(m0, 12), mov(12, 128)]
    vertex('relative-bounded', [*bounded, 0x7E0C0308, alias],
           contains=['uint r0 = b0[0] & 1u;', 'uint r2 = r0 == 0u ? id : r1;'])
    vertex('relative-bounded-hole', [*bounded, alias], rel)
    vertex('relative-shift-only', [*load, sop(0x8F000000, 12, 12, 129), mov(m0, 12), alias],
           'SMovB32')
    out = pixel('relative-bounded', [sop(0x87000000, 12, 1, 129), mov(m0, 12), 0x7E008700],
                contains=['uint s8 = user_data[1] & 1u;', 'uint r16 = s8 == 0u ? r0 : r4;'])
    for bit, expected in enumerate((0x80000003, 0x7FFFFFFC)):
        evaluate(out.replace('s8', f'{bit}u'), 'r16', expected)

    # A formatted read indexed by vertex ID can vary across active lanes.
    # Shifting it by one proves evenness alone. Keep the first-lane rejection.
    formatted = [0xE0002000, 0x80020C05, 0xBF8C3F70]
    vertex('relative-varying', [*formatted, 0x341A1881, 0x7E18050D, mov(m0, 12), alias],
           'VReadfirstlaneB32')

    out = pixel('floor', [0x7E001B00], contains=['rdna_floor_i32(r0, false)'])
    helper = re.search(r'inline uint rdna_floor_i32.*?\n}', out, re.S)[0]
    vertex('floor', [0x7E0A1B05], contains=[helper, 'rdna_floor_i32(id, false)'])
    pixel('floor-scalar', [0x7E001A81], 'VCvtFlrI32F32')
    vertex('floor-missing', [0x7E0A1B1E], 'VCvtFlrI32F32')
    # Convert a distinct VGPR produced by a texture or formatted buffer read.
    # VM(1) leaves the only result pending, even with a later full drain.
    for stage, load, convert, operand in [
            (pixel, [0x7E0802F0, 0x7E0A02F0, 0xF09C0108, 0x00400804], 0x7E001B08, 'as_type<uint>(texel16.x)'),
            (vertex, [0xE0042000, 0x80021805], 0x7E0A1B18, 'word56_0')]:
        stage('floor-ready', [*load, 0xBF8C3F70, convert], contains=[f'rdna_floor_i32({operand}, false)'])
        for wait in ([], [0xBF8C3F71]):
            stage('floor-pending', [*load, *wait, convert, 0xBF8C3F70], 'VCvtFlrI32F32')

    source += helper.replace('inline ', 'constexpr ') + '\n'
    for bits, expected in [
            (0x80000000, 0), (0x007FFFFF, 0), (0x80800000, -1), (0xBF000000, -1),
            (0xBF7FFFFF, -1), (0xBF800000, -1), (0xBF800001, -2), (0x3FFFFFFF, 1),
            (0x4EFFFFFF, 2147483520), (0xCEFFFFFF, -2147483520),
            (0x4F000000, 2147483647), (0xCF000000, -2147483648),
            (0x4F000001, 2147483647), (0xCF000001, -2147483648),
            (0x7F800000, 2147483647), (0xFF800000, -2147483648),
            # The frontend selects the saturation endpoint by NaN sign.
            (0x7F800001, 2147483647), (0xFF800001, -2147483648),
            (0x7FC00001, 2147483647), (0xFFC00001, -2147483648)]:
        for preserve in ('false', 'true'):
            source += f'static_assert(rdna_floor_i32({bits}u, {preserve}) == {expected & 0xFFFFFFFF}u);\n'
    # Only negative subnormals change their integer result when flushed.
    for bits in (0x80000001, 0x807FFFFF):
        source += f'static_assert(rdna_floor_i32({bits}u, false) == 0u);\n'
        source += f'static_assert(rdna_floor_i32({bits}u, true) == 0xffffffffu);\n'
    subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                   input=source, text=True, check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--probe', required=True)
    run(parser.parse_args().probe)
