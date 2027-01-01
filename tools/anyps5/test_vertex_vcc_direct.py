"""CPU controls for the direct x4 VCCZ alternate. Set PS5_TEST_SHADER_PROBE and PS5_TEST_CXX."""
import os
import re
import struct
import subprocess
import tempfile
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import LOAD_WAIT, VM_WAIT, mov


# The comparison sees the first retired word from s[24:27]+64.
PRIOR = [0xf4280c0c, 0xfa000040, LOAD_WAIT]
GT = [0x7c0900f9, 0x86860030]
QUAD = [0xf428010c, 0xfa000020, LOAD_WAIT]  # s[4:7], same descriptor +32
USE = [0x7e0a0204, 0x7e100207]


BASE = [0xf4000d0f, 0xfa000000, LOAD_WAIT]  # s[30:31]+0
RAW = [0xf400010f, 0xfa000004, LOAD_WAIT]   # s[30:31]+4 into s4
FIELD = [0x9385ff04, 0x000c000e]  # s5 = s4[25:14], unsigned
LOW = [0x93eaff04, 0x0001001a]  # VCC_LO = s4[26], unsigned
MASK = 0x876b9f04  # VCC_HI = s4 & 31
COMPARE = 0xbf066a80  # 0 == VCC_LO
CAPTURE = 0x8580807e  # s[0:1] = SCC ? EXEC : 0
SHIFT = 0x8f6a846b  # VCC_LO = VCC_HI << 4
CHOOSE = [0xd5010000, 0x20b08]  # v0 = s[0:1] ? v5 : v8
GROUP = [*RAW, *FIELD, *LOW, MASK, COMPARE, CAPTURE, SHIFT, *CHOOSE]
# Mandatory x4 and nested x4 both use s[28:29] + ((word & 31) << 4).
TABLE_BASE = BASE + [0x876b9f34, SHIFT, 0xf4080e0e, 0xd4000000, LOAD_WAIT]
TABLE = [0xf408000e, 0xd4000000, LOAD_WAIT]
FIELDS = [0x876bff03, 0xfff80000, 0x9386ff04, 0x70007, 0x8f6a8c06, 0x88076a6b,
          0x93eaff04, 0x20005, 0x98eaff6a, 12 << 16]
# Four synthetic 12-bit values with nonzero padding in each halfword.
PAIR = [mov(72, 255), 0xfabc8001, mov(73, 255), 0xffffa234]
WIDE = 0x94ea6a48
# The unconditional table is s[56:59], indexed from s52. Apply the same
# control rewrite and byte offset as the conditional s[0:3] and s4.
XYZ_BASE = PAIR + TABLE_BASE + [
    0x9397ff34, FIELD[1], 0x876bff3b, FIELDS[1], 0x9386ff34, FIELDS[3],
    *FIELDS[4:6], 0x93eaff34, *FIELDS[7:], WIDE, 0x886a6a07, 0xbf068006, 0x853b6a3b,
    0xe0082000, 0x170e0905, VM_WAIT]
XYZ_ARM = GROUP + TABLE + FIELDS + [WIDE, 0x886a6a07, 0xbf068006, 0x85036a03]
XYZ = [0xe0082000, 0x05000000, VM_WAIT]
VOTES = [GT[0], 0x86860005, GT[0], 0x86868406, GT[0], 0x86868607]


def nested(active, alternate=(0x7e0a0283,), outer=(), gap=(), vote_reg=48):
    target = [*QUAD, *VOTES, *gap, 0xbf860001 + len(active), *active,
              0xbf820000 + len(alternate), *alternate]
    return [0xf428000c | vote_reg << 6, *PRIOR[1:], GT[0], 0x86860000 | vote_reg,
            0xbf860003 + len(outer), *outer, 0x7e0a0281, 0x7e100282,
            0xbf820000 + len(target), *target]


def matrix(base):
    return [0xf430000a | base << 6, 0xfa000000, LOAD_WAIT] + XYZ_BASE


def transform(base):
    return [0xd541000b, (base+12) << 18 | 0x20400 | (base+8),
            0xd541000a, (base+13) << 18 | 0x20400 | (base+9),
            0xd541000c, (base+14) << 18 | 0x20400 | (base+10),
            0xd5410002, 0x42e0200 | (base+4),
            0x3e140200 | (base+5), 0x3e180200 | (base+6),
            0x3e040000 | base, 0x3e140000 | (base+1), 0x3e180000 | (base+2)]


def vector(reg, value):
    return [0x7e0002ff | reg << 17, struct.unpack('<I', struct.pack('<f', value))[0]]


def direction(base, swapped=False):
    # Independent assembly of both squared lengths and cross product.
    reverse = base == 32 and not swapped
    x = 12 if reverse else 11

    def scale(d, a, b):
        if reverse:
            a, b = b, a
        return 0x10000100 | d << 17 | b << 9 | a

    return [0x08020507 if swapped else 0x08020506, 0x08041506 if swapped else 0x08041507,
            0x08001909, 0x10140301, 0x3e140502, 0x3e140100, 0x201414ff, 0x322bcc77, 0x7e145d0a,
            scale(0, 10, 0), scale(2, 10, 2), scale(x, 10, 1), 0x10020103, 0x101c0504,
            0x10220110 | x << 9, 0x7e0002f9 | (23-x) << 17, 0x00160600 | x,
            0x7e1a02f9, 0x00160602, 0xd51f0001, 0x40022102, 0xd51f000e, 0x40020700 | x,
            0xd51f0011, 0x40020900, 0x7e1e02f9, 0x00160600,
            0x10000301, 0x3e002311, 0x3e001d0e, 0x200000ff, 0x322bcc77, 0x7e005d00,
            scale(10, 0, 1), scale(x, 0, 17), scale(14, 0, 14)]


def incoming(base, swapped=False):
    # Retired x8 at +0, same descriptor as the two votes.
    return (matrix(base) + [0xf42c000c, 0xfa000000, LOAD_WAIT] +
            vector(7 if swapped else 6, 53) + vector(6 if swapped else 7, 62) +
            vector(9, 72) + vector(3, 1) + vector(4, 0) + vector(16, 0) + vector(14, 0))


def third_vote(x):
    arm = [0x10002001, 0x10020802, 0x10040600, 0x7e140200, 0x7e000201 | x << 17,
           0xd51f0000, 0x20020602, 0xd51f0001, 0x20022000, 0xd51f0002, 0x20020801,
           0x7e1c0202, 0x10060100, 0x3e060301, 0x3e060502, 0x200606ff, 0x322bcc77, 0x7e065d03]
    for n, d in enumerate((23-x, 13, 15)):
        arm += [0x100000f9 | d << 17 | (n if x == 11 else 3) << 9,
                0x16060603 if x == 11 else 0x06160600 | n]
    fourth = [0x10000703, 0x7e1c0280, 0x3e000904, 0x200000ff, 0x322bcc77, 0x7e005d00,
              0x101608f9 if x == 11 else 0x101800f9, 0x16060600 if x == 11 else 0x06160604,
              0x10140700 if x == 11 else 0x10140103, 0x101e0110 | x << 9,
              0x100000f9 | (23-x) << 17 | x << 9, 0x06160610, 0x101a1510, 0xd51f000f, 0x4002070a]
    return [0x87ea047e, 0xbf860019, *arm, 0xbf820011, 0x87ea067e, 0xbf86000f, *fourth]


# The pre-branch load snapshots s[0:3] and replaces v0, its own index.
COUNT = [0xf4200106, 0xfa000000]
COVER = [0xf428100c, 0xfa000060]
XYZW = [0xe00c2000, 0x06000000]
BFM = 0x92009788
FIRST = [0x7e100c04, BFM, 0x7e0a0d05, VM_WAIT, 0x100802f9, 0x26862600]
SECOND = [0xf4241a8c, 0xfa000050, 0x7e225508, 0x102400f9, 0x26862600,
          0xd54a0010, 0x041202ff, 0x80000000, LOAD_WAIT, 0x1008d6f9, 0x8686066a,
          0x10222305, 0xd54a0013, 0x044a00ff, 0x80000000, 0x7e204310, 0x7e245504,
          0x7e224311, 0x7e264313, 0x7c0820f9, 0x06868280, 0x10242503, 0xd51f0005,
          0x20022308, 0x7c0826f9, 0x06868080, 0x10262113, 0x7e104312, 0x7e0a0f05,
          0x7c082680, 0xd5410004, 0x440e0908, 0x4c060a80, 0x7e080f04, 0xd76d0003,
          0x040d8204, 0xd5690004, 0x00020804, 0x02060705, 0x4a060903]


def exponent(active=FIRST, cover=COVER, count=COUNT, before=(), compare=0xbf088004,
             gap=XYZW, branch=0xbf840000, suffix=(VM_WAIT,)):
    return [*cover, *count, 0xf408000e, 0xfa000000, LOAD_WAIT, mov(6, 128),
            0x7e000305, *before, compare, *gap, branch + len(active), *active, *suffix]


XY_TAIL = [0xe0042000, 0x80020303, VM_WAIT, 0x081008f2, 0x080a06f2, 0xd5010004,
           0x000a1104, 0xd5010003, 0x00020b03]
COVER_XY = [0xe0042000, 0x80020905, VM_WAIT]


def branch(target, skip=0, vote=0xbf860003):
    # Positive: set v5/v8 to 1/2 and jump over the entire alternate.
    return [vote, 0x7e0a0281, 0x7e100282, 0xbf820000 | (len(target)+skip), *target]


class DirectVcc(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

    def test_exponent_join(self):
        # Read v3 only after the common drain. A second SCC0 tests the
        # unchanged count vote after both the mask and vector predicates.
        suffix = [VM_WAIT, 0x7e0a0303, 0xbf840001, 0x7e100285]
        for reverse in (False, True):
            rest = SECOND.copy()
            if reverse:
                rest[23], rest[31], rest[-1] = 0x40021111, 0x240e1104, 0x4a060704
                rest[0] += 2
            cover = [COVER[0] + 2, COVER[1]] if reverse else COVER
            stage = self.lower(exponent(FIRST + rest, cover, suffix=suffix))
            self.assertEqual(stage.count('2139095040u'), 2)
            self.assertEqual(re.findall(r'\? b(?:16|20)\[(\d+)\]', stage), ['20', '21'])
            self.assertIn('#pragma clang fp contract(off)', stage)
            helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
            body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                             r'as_type<float>\((\w+)\)', stage, re.S)
            # Runtime IEEE arithmetic permits inactive reciprocal-of-zero.
            # A null pair on bypass catches even a speculative word read.
            code = """
#include <bit>
#include <cmath>
using std::abs;
using std::trunc;
using uint = unsigned;
template<class T, class U> T as_type(U x) { return std::bit_cast<T>(x); }
float saturate(float x) { return x > 0 ? (x < 1 ? x : 1) : 0; }
""" + helper[0] + """
bool run(uint count, float x, float y, uint expected) {
    struct uint2 { uint x, y; };
    uint2 shapes[]{{4,7}};
    uint id = 6, inst = 42, b4[]{count}, pair[22]{}, data0[28]{};
    pair[20] = pair[21] = as_type<uint>(2.0f);
    auto b16 = count ? pair : nullptr;
    auto b20 = b16;
    data0[24] = as_type<uint>(x);
    data0[25] = as_type<uint>(y);
    data0[27] = as_type<uint>(11.0f);
    {
""" + body[1] + f"return {body[2]} == expected && {body[3]} == (count ? 5u : inst);\n}}\n}}\n" + """
int main() {
    return !(run(0, 1, 1, as_type<uint>(11.0f)) && run(4, 1, 1, 14) &&
             run(4, 1, -1, 13) && run(4, -1, 1, 13) && run(4, -1, -1, 14) &&
             run(0x80000000u, 1, 1, 0x80000006u));
}
"""
            with tempfile.TemporaryDirectory() as tmp:
                exe = os.path.join(tmp, 'exponent')
                subprocess.run([os.environ.get('PS5_TEST_CXX', 'c++'), '-std=c++20',
                                '-x', 'c++', '-', '-o', exe], input=code, text=True, check=True)
                subprocess.run([exe], check=True)

    def test_exponent_counts(self):
        for width, shift in ((8, 23), (40, 23), (8, 55), (40, 55), (0, 23), (32, 55),
                             (64, 0), (31, 32), (1, 63), (8, 24)):
            op = 0x92000000 | (128+shift) << 8 | (128+width)
            bits = (((1 << (width & 31))-1) << (shift & 31)) & 0xffffffff
            self.assertIn(f'= {bits}u;', self.lower([op, 0x7e0a0200]))
            active = [FIRST[0], op, *FIRST[2:]]
            if bits == 0x7f800000:
                self.assertIn('2139095040u', self.lower(exponent(active)))
            else:
                self.lower(exponent(active), 'SBfmB32')

    def test_exponent_rejections(self):
        for change in (dict(compare=0xbf068004), dict(branch=0xbf850000),
                       dict(before=[mov(4, 129)]), dict(count=[COUNT[0], COUNT[1]+4]),
                       dict(gap=XYZW + [0xbf068080]), dict(gap=XYZW + [VM_WAIT]),
                       dict(active=FIRST + [0x7e100281])):
            self.lower(exponent(**change), 'SBfmB32')
        for index, flip, op in ((0, 1 << 17, 'SBfmB32'), (1, 1 << 16, 'SBfmB32'),
                                (2, 1, 'VCvtF32U32'), (3, 1, 'SWaitcnt'),
                                (5, 1 << 29, 'VMulF32')):
            bad = FIRST.copy()
            bad[index] ^= flip
            self.lower(exponent(bad), op)
        self.lower(exponent(suffix=[0x7e0a0301, VM_WAIT]), 'VMovB32')
        self.lower(exponent(suffix=[VM_WAIT, 0x7e0a0200]), 'VMovB32')
        for reg in (0, 1, 2, 3, 106, 107):
            self.lower(exponent(FIRST + SECOND, suffix=[VM_WAIT, 0x7e0a0200 | reg]), 'VMovB32')
        for cover in ([], [0xf420100c, 0xfa000050], [COVER[0]+2, COVER[1]]):
            self.lower(exponent(FIRST + SECOND, cover), 'SBufferLoadDwordx2')
        for index, flip, op in ((1, 4, 'SBufferLoadDwordx2'), (4, 1, 'VMulF32'),
                                (7, 1, 'VBfiB32'), (8, 0x100, 'SWaitcnt'),
                                (20, 0x200, 'VCmpGtF32'), (31, 0x60001800, 'VMadF32'),
                                (39, 0x507, 'VAddNcU32')):
            bad = SECOND.copy()
            bad[index] ^= flip
            self.lower(exponent(FIRST + bad), op)

    def test_exponent_binding(self):
        body = FIRST + SECOND + XY_TAIL
        rejected = self.lower(exponent(body), 'BufferLoadFormatXy')
        self.assertIn('SCC XY requires unconditional formatted view', rejected)
        self.lower(exponent(body, before=COVER_XY))
        self.lower(exponent(body + [0xbf820001], before=COVER_XY,
                            suffix=[VM_WAIT, 0x7e0a0281]), 'SBranch')

    def test_ordered_vote(self):
        for offset in (0, 1):
            # Reuse the old comparison SGPR after the vote, without
            # changing either VCC half. Cover both halves of the payload.
            use = [0x7e0a0204 + offset, 0x7e100207 - offset]
            stage = self.lower(PRIOR + GT + [mov(48, 129)] + branch(QUAD + use))
            self.assertEqual(stage.count('[[buffer('), 1)
            self.assertIn('[[buffer(16)]]', stage)
            helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
            body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                             r'as_type<float>\((\w+)\)', stage, re.S)
            code = 'using uint = unsigned;\n' + helper[0].replace('inline ', 'constexpr ') + """
constexpr bool run(uint bits, uint x, uint y) {
    uint b16[20]{};
    b16[16] = bits;
    for (uint i = 8; i < 12; ++i) b16[i] = i + 100;
""" + body[1] + f"return {body[2]} == x && {body[3]} == y;\n}}\n"
            for bits in (1, 0x3f800000, 0x7f800000):
                code += f'static_assert(run({bits}u, 1, 2));\n'
            for bits in (0, 0x80000000, 0xbf800000, 0xff800000, 0x7fc00001, 0xff800001):
                code += f'static_assert(run({bits}u, {108+offset}, {111-offset}));\n'
            self.compile_join(code)

    def test_private_comparisons(self):
        # Test word 1 into VCC, then words 2/3 into the private pairs.
        arm = branch(QUAD + VOTES + [0xbf860001, 0x7e0a0283])
        self.lower(PRIOR + GT + arm)
        for reg in (4, 5, 6, 7, 106, 107):
            self.lower(PRIOR + GT + arm + [0x7e0a0200 | reg], 'VMovB32')
        # The direct path wrote no temporary descriptor in s[0:3].
        self.lower([mov(0, 129)] + PRIOR + GT + arm + [0x7e0a0200])
        for reg in range(4, 8):
            self.lower(PRIOR + GT + branch(QUAD + USE) + [0x7e0a0200 | reg], 'VMovB32')
        self.lower(PRIOR + GT + branch(QUAD + VOTES[:3] + [0x86868405]), 'VCmpGtF32')

    def check_nested_join(self, stage, fallback, cases=((31, 31),), upper=False,
                          matrix=False, rounding=False, joined=False, axis=None):
        helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
        body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        wide = re.search(r'inline uint vertex_extract64.*?\n}', stage, re.S)
        helpers = helper[0] + (wide[0] if wide else '')
        code = '#include <algorithm>\nusing std::min;\n' if wide else ''
        if matrix:
            code += '#include <bit>\nusing std::bit_cast;\n'
            code += 'template<class T, class U> constexpr T as_type(U x) { return bit_cast<T>(x); }\n'
        if axis:
            # Exercise exact unit lengths and the positive floor in the
            # generated C++ body, without depending on a GPU rsqrt.
            code += """
namespace fixture {
constexpr float fmax(float a, float b) { return a > b ? a : b; }
constexpr float rsqrt(float x) {
    double y = 1;
    for (int n = 0; n < 40; ++n) y = (y + x/y) / 2;
    return float(1/y);
}
"""
        code += 'using uint = unsigned;\n'
        code += helpers.replace('inline ', 'constexpr ') + """
constexpr bool run(uint outer, uint inner, uint next, uint x, uint y, uint raw = 31, uint last = 0) {
    struct uint2 { uint x, y; };
    uint2 shapes[]{{0, 42}, {4, 43}};
    uint b16[20]{}, b0[]{raw}, data0[]{31,32,33}, id = 41, inst = 42;
    uint b20[4]{}, xyz[172]{};
    for (uint n = 0; n < 3; ++n) {
        xyz[4*id+n] = 101+n;
        xyz[4*inst+n] = 201+n;
    }
    const uint* data1 = !outer && inner ? xyz : nullptr;
    uint b22[]{0}, b1[]{0, 0, 0, 0xabcdef01u};
    b16[16] = outer;
    b16[9] = inner;
    b16[10] = next;
    b16[11] = last;
"""
        if matrix:
            code += """
    uint b12[16]{};
    for (uint j = 0; j < 12; ++j) b12[j+j/3] = as_type<uint>(float(j+1));
    for (uint n = 0; n < 3; ++n) xyz[4*id+n] = as_type<uint>(float(n+2));
"""
            if rounding:
                code += 'b12[8] = 0x3f800001u; xyz[4*id+2] = 0x3f7ffffeu; b12[12] = 0xbf800000u;'
        if axis:
            code += """
    // Vary translation to produce a length-two Z difference or
    // coincident points. Both use the same guarded XYZ allocation.
    if (raw == 1 || raw == 2) b12[12] = as_type<uint>(11.0f);
    if (raw == 1) b12[14] = as_type<uint>(10.0f);
    b16[0] = as_type<uint>(2.0f);
    b16[1] = as_type<uint>(3.0f);
    b16[2] = as_type<uint>(4.0f);
"""
        code += "\n{" + body[1] + f"return {body[2]} == x && {body[3]} == y;\n}}\n}}\n"
        if axis:
            # Outer skip, third vote, then fourth vote. No path reads data1.
            code += f"static_assert(run(1, 1, 1, {fallback}, 2));\n"
            code += f"static_assert(run(0, 0, 1, as_type<uint>({2 if axis == 10 else 4}.0f), 42));\n"
            code += f"static_assert(run(0, 0, 0, as_type<uint>({1 if axis == 10 else 0}.0f), 42, 31, 1));\n"
        else:
            code += f"static_assert(run(1, 1, 1, {32 if joined else 1}, 2));\n"
            code += f"static_assert(run(0x7fc00000u, 0x80000000u, 1, {32 if joined else 3}, 42));\n"
        code += f"static_assert(run(0, 0, 0, {fallback}, 42));"
        if upper:
            code += "\nstatic_assert(run(0, 0, 0, 4, 42, 0, 1));"
        for raw, expected in cases:
            code += f"\nstatic_assert(run(0, 1, 1, {expected}, 42, {raw}u));"
        if axis:
            code += "\n}"
        self.compile_join(code)

    def test_direction_join(self):
        for base, swapped in ((36, False), (32, False), (32, True)):
            x = 12 if base == 32 and not swapped else 11
            active = XYZ_ARM + XYZ + transform(base) + direction(base, swapped)
            prior = incoming(base, swapped)
            for dst, expected in ((10, 0), (14, 'as_type<uint>(-1.0f)')):
                body = prior + nested(active, third_vote(x), vote_reg=64) + [0x7e0a0300 | dst]
                stage = self.lower(body)
                self.assertIn('#pragma clang fp contract(off)', stage)
                self.assertNotIn('fma(', stage)
                self.assertEqual(stage.count('rsqrt('), 4)
                self.assertEqual(stage.count('[[buffer(16)]]'), 1)
                # (53,62,72) - (52,62,72) is +X. Its normalized
                # cross product with +Y has negative Z in v14.
                cases = [(0, expected), (1, 'as_type<uint>(1.0f)' if dst == 10 else 0), (2, 0)]
                self.check_nested_join(stage, 32 if dst == 10 else 0, cases, matrix=True, axis=dst)

    def test_direction_rejections(self):
        prior = incoming(36)
        prefix = XYZ_ARM + XYZ + transform(36)
        ops = direction(36)
        for index, flip, op in ((0, 1, 'VSubF32'), (1, 1, 'VSubF32'), (2, 1 << 17, 'VSubF32'),
                                (4, 1 << 17, 'VMacF32'), (7, 1, 'VMaxF32'), (8, 1, 'VRsqF32'),
                                (9, 1, 'VMulF32'), (16, 1 << 20, 'VMacF32'),
                                (20, 1 << 30, 'VMacF32'), (22, 1, 'VMacF32'),
                                (29, 1 << 17, 'VMacF32'), (35, 1, 'VMulF32')):
            bad = ops.copy()
            bad[index] ^= flip
            self.lower(prior + nested(prefix + bad, vote_reg=64), op)
        self.lower(prior + nested(prefix[:-1] + ops, vote_reg=64), 'VSubF32')
        self.lower(prior + nested(prefix + ops[:1] + [0x7e040280] + ops[1:], vote_reg=64), 'VSubF32')
        self.lower(matrix(36) + nested(prefix + ops, vote_reg=64), 'VSubF32')
        self.lower(prior + nested(prefix + ops + [ops[0]], vote_reg=64), 'VSubF32')

    def test_direction_bypass_rejections(self):
        prior = incoming(36)
        active = XYZ_ARM + XYZ + transform(36) + direction(36)
        alternate = third_vote(11)
        for j in range(3):
            self.lower(prior + [mov(j, 129)] + nested(active, alternate, vote_reg=64), 'VMulF32')
        for index, change, op in ((2, 1, 'VMulF32'), (5, 1, 'VMovB32'), (8, 1, 'VMacF32')):
            bad = alternate.copy()
            bad[index] ^= change
            self.lower(prior + nested(active, bad, vote_reg=64), op)
        # A VCCZ on the old predicate does not establish the payload[2] vote.
        self.lower(prior + nested(active, [0x7e140280] + alternate[1:], vote_reg=64), 'VMulF32')
        self.lower(prior + nested(active, alternate, vote_reg=64) + [0x7e0a0201], 'VMovB32')

    def test_nested_transform(self):
        for base in (32, 36):
            ops = transform(base)
            for dst, result in ((2, 52), (10, 62), (12, 72)):
                active = XYZ_ARM + XYZ + ops + [0x7e0a0300 | dst]
                stage = self.lower(matrix(base) + nested(active, vote_reg=64))
                self.assertIn('#pragma clang fp contract(off)', stage)
                self.assertEqual(len(re.findall(r'float p\d+ = ', stage)), 9)
                self.assertNotIn('fma(', stage)
                self.check_nested_join(stage, 3, [(0, f'as_type<uint>({result}.0f)')], matrix=True)
            # v10 held mandatory Y before either branch. Read it after
            # reconvergence, including both paths which skip the transform.
            stage = self.lower(matrix(base) + nested(XYZ_ARM + XYZ + ops, vote_reg=64) + [0x7e0a030a])
            self.check_nested_join(stage, 32, [(0, 'as_type<uint>(62.0f)')], matrix=True, joined=True)
            # (1+2^-23)*(1-2^-23) rounds to 1 before adding -1.
            stage = self.lower(matrix(base) + nested(XYZ_ARM + XYZ + ops[:2] + [0x7e0a030b], vote_reg=64))
            self.check_nested_join(stage, 3, [(0, 0)], matrix=True, rounding=True)

    def test_nested_transform_rejections(self):
        ops = transform(32)
        prior = matrix(32)
        active = XYZ_ARM + XYZ
        self.lower(prior + nested(XYZ_ARM + XYZ[:2] + ops), 'VMadF32')
        self.lower(prior + nested(XYZ_ARM + XYZ[:2] + [VM_WAIT+1] + ops), 'SWaitcnt')
        self.lower(prior + nested(active + [0x7e040281] + ops), 'VMadF32')
        self.lower(prior + nested(active + ops[:8] + [0x7e140281] + ops[8:]), 'VMacF32')
        for reg in (32, 37, 42, 44):
            self.lower(prior + [mov(reg, 129)] + nested(active + ops), 'VMadF32')
        self.lower([prior[0], 0xfa000010] + prior[2:] + nested(active + ops), 'VMadF32')
        # Wrong destination, ABS, source, Z, addend, NEG, fused MAD,
        # wrong accumulator, fused MAC and wrong final coefficient.
        for index, flip in ((0, 9), (0, 256), (1, 1), (1, 512), (1, 1 << 18),
                            (1, 1 << 29), (0, 0x0a0000), (8, 1 << 17), (8, 0x68000000), (12, 1)):
            bad = ops.copy()
            bad[index] ^= flip
            self.lower(prior + nested(active + bad), '(?:VMadF32|VMacF32|VFmaF32)')
        wrong = nested(active + ops)
        wrong[-len(active + ops)-3] ^= 0x10000
        self.lower(prior + wrong, 'SCbranchVccz')
        self.lower(prior + nested(active + ops) + [0x7e0a030c], 'VMovB32')

    def test_nested_word_join(self):
        # The skipped raw load restores the word-2 vote in s[4:5].
        alternate = [0x87ea047e, 0xbf860001, 0x7e0a0283]
        arm = nested(RAW + [0x7e0a0204], alternate)
        stage = self.lower(BASE + arm)
        self.check_nested_join(stage, 41)
        self.lower(BASE + arm + [0x7e0a0204], 'VMovB32')
        self.lower(BASE + nested(RAW, [0x7e0a0204]), 'VMovB32')

    def test_nested_field(self):
        active = RAW + FIELD + [0x7e0a0205]
        # On bypass, EXEC & s[4:5] still tests payload[2].
        alternate = [0x87ea047e, 0xbf860001, 0x7e0a0283]
        cases = ((0xfc003fff, 0), (1 << 14, 1), (1 << 25, 2048), (0xffffffff, 4095))
        self.check_nested_join(self.lower(BASE + nested(active, alternate)), 41, cases)
        for use in ([0x7e0a0204], [0x7e0a0205]):
            self.lower(BASE + nested(active, use), 'VMovB32')
            self.lower(BASE + nested(active) + use, 'VMovB32')
        # Exercise the shared BFE lowering with an observable SCC consumer
        # outside the guarded region, where scalar selects are permitted.
        stage = self.lower(RAW + FIELD + [0x85068182, 0x7e0a0205, 0x7e100206])
        self.assertRegex(stage, r'uint (r\d+) = \(b22\[0\] >> 14u\) & 4095u;\s+'
                                r'uint r\d+ = \(\1 != 0u\) \? 2u : 1u;')
        # A previously defined SCC survives the load alone. After BFE,
        # neither the old SCC nor the arm-local nonzero test may escape.
        prefix = [0xbf068080] + BASE
        branch_scc = [0xbf840001, 0x7e0a0283]
        self.lower(prefix + nested(RAW) + branch_scc)
        self.lower(prefix + nested(active) + branch_scc, 'SCbranchScc0')
        self.lower(prefix + nested(active, branch_scc), 'SCbranchVccz')

    def test_nested_field_rejections(self):
        op, field = FIELD
        for literal in (field-1, field+1, field | 32, 14, 11 << 16 | 14,
                        19 << 16 | 14, 33 << 16 | 14, field | 0x80000000):
            self.lower(BASE + nested(RAW + [op, literal]), 'SBfeU32')
        for other in (op+1, op-0x10000, op+0x10000, 0x93eaff04):
            self.lower(BASE + nested(RAW + [other, field]), 'SBfeU32')
        self.lower(BASE + nested(RAW + [op+0x800000, field]), 'SBfeI32')
        self.lower(BASE + nested(RAW + [0x93858004]), 'SBfeU32')  # inline instead of literal
        for prefix in ([], RAW[:2], RAW + [0x7e0a0204], RAW + FIELD):
            self.lower(BASE + nested(prefix + FIELD), 'SBfeU32')
        self.lower(BASE + nested(RAW + [mov(4, 129)] + FIELD), 'SMovB32')
        self.lower(nested(RAW + FIELD), 'SLoadDword')
        self.lower(BASE + nested(RAW, FIELD), 'SBfeU32')

    def test_nested_vcc_low(self):
        active = RAW + FIELD + LOW
        # Bypass sees the original (false) inner vote. The active arm can
        # still consume both results, even when their zero tests disagree.
        bypass = [0x7e0a0283, 0xbf860001, 0x7e0a0284]
        cases = ((0, 0), (1 << 26, 1), (0xfbffffff, 0), (0xffffffff, 1))
        self.check_nested_join(self.lower(BASE + nested(active + [0x7e0a026a], bypass)), 3, cases)
        alternate = [0x87ea047e, 0xbf860001, 0x7e0a0283]
        first = ((1 << 26, 0), (0xfbffffff, 4095), (0xffffffff, 4095))
        self.check_nested_join(self.lower(BASE + nested(active + [0x7e0a0205], alternate)), 41, first)
        # Observe the shared lowering's last SCC outside the guarded arm.
        stage = self.lower(active + [0x85068182, 0x7e0a026a, 0x7e100206])
        self.assertRegex(stage, r'uint (r\d+) = \(b22\[0\] >> 26u\) & 1u;\s+'
                                r'uint r\d+ = \(\1 != 0u\) \? 2u : 1u;')

    def test_nested_vcc_low_scope(self):
        active = RAW + FIELD + LOW
        self.lower(BASE + nested(active + [0x7e0a026b]), 'VMovB32')
        self.lower(BASE + nested(active + vertex.SELECT), 'VCndmaskB32')
        for reg in (4, 5, 106, 107):
            use = [0x7e0a0200 | reg]
            self.lower(BASE + nested(active, use), 'VMovB32')
            self.lower(BASE + nested(active) + use, 'VMovB32')
        self.lower(BASE + nested(active) + vertex.SELECT, 'VCndmaskB32')
        self.lower([0xbf068080] + BASE + nested(active) + [0xbf840001, 0x7e0a0283], 'SCbranchScc0')

    def test_nested_vcc_low_rejections(self):
        op, field = LOW
        prefix = RAW + FIELD
        for literal in (26, field-1, field+1, field | 32, 2 << 16 | 26,
                        7 << 16 | 26, field | 0x80000000):
            self.lower(BASE + nested(prefix + [op, literal]), 'SBfeU32')
        for other in (op+1, op+0x10000, FIELD[0]):
            self.lower(BASE + nested(prefix + [other, field]), 'SBfeU32')
        self.lower(BASE + nested(prefix + [op+0x800000, field]), 'SBfeI32')
        self.lower(BASE + nested(prefix + [0x93ea8004]), 'SBfeU32')
        for before in (RAW[:2], RAW, RAW + [0x7e0a0281, 0x7e100282], prefix + LOW):
            self.lower(BASE + nested(before + LOW), 'SBfeU32')
        for reg in (4, 5, 106, 107):
            self.lower(BASE + nested(prefix + [mov(reg, 129)] + LOW), 'SMovB32')
        self.lower(BASE + nested(prefix, LOW), 'SBfeU32')
        self.lower(nested(prefix + LOW), 'SLoadDword')

    def test_nested_field_group(self):
        # Toggle the two field boundaries, bit 26 and the five low bits
        # independently. Both bypasses must still see the original votes.
        values = (0, 1, 31, 32, 1 << 14, 1 << 25, 1 << 26, 0xfbffffff, 0xffffffff)
        alternate = [0x87ea047e, 0xbf860001, 0x7e0a0283]
        for source, expected in ((107, lambda x: x & 31), (106, lambda x: (x & 31) << 4),
                                 (5, lambda x: (x >> 14) & 4095),
                                 (256, lambda x: 42 if x & (1 << 26) else 41)):
            active = GROUP + [0x7e0a0200 | source]
            cases = [(raw, expected(raw)) for raw in values]
            self.check_nested_join(self.lower(BASE + nested(active, alternate)), 41, cases)
        bypass = [0x7e0a0283, 0xbf860001, 0x7e0a0284]
        self.check_nested_join(self.lower(BASE + nested(GROUP + [0x7e0a026b], bypass)), 3)
        # Observe the shared AND lowering's SCC before the compare replaces it.
        stage = self.lower(GROUP[:8] + [0x85068182, 0x7e0a026b, 0x7e100206])
        self.assertRegex(stage, r'uint (r\d+) = b22\[0\] & 31u;\s+'
                                r'uint r\d+ = \(\1 != 0u\) \? 2u : 1u;')

    def test_nested_field_group_scope(self):
        for active in (GROUP[:8], GROUP[:9], GROUP[:10], GROUP[:11], GROUP):
            self.lower(BASE + nested(active))
            self.lower(BASE + nested(active + vertex.SELECT), 'VCndmaskB32')
            self.lower([0xbf068080] + BASE + nested(active) + [0xbf840001, 0x7e0a0283], 'SCbranchScc0')
        for reg in (0, 1, 4, 5, 106, 107):
            use = [0x7e0a0200 | reg]
            self.lower(BASE + nested(GROUP, use), 'VMovB32')
            self.lower(BASE + nested(GROUP) + use, 'VMovB32')
        # Bypass retains the incoming VCC predicate, never the private s[0:1].
        self.lower(BASE + nested(GROUP, vertex.SELECT))
        self.lower(BASE + nested(GROUP, CHOOSE), 'VCndmaskB32')
        for pair in (CHOOSE, vertex.SELECT):
            self.lower(BASE + nested(GROUP) + pair, 'VCndmaskB32')
        self.lower(BASE + nested(GROUP + [0xf408000e, 0xd4000000]), 'SLoadDwordx4')

    def test_nested_field_group_rejections(self):
        for index, changes, op in (
                (7, (1, 0x100, 0x10000), 'SAndB32'),
                (8, (1, 0x100), 'SCmpEqU32'),
                (9, (0x20000, 0x100), 'SCselectB64'),
                (10, (1, 0x100, 0x10000), 'SLshlB32'),
                (11, (1,), 'VCndmaskB32'),
                (12, (1, 1 << 9, 2 << 18), 'VCndmaskB32')):
            for change in changes:
                bad = GROUP.copy()
                bad[index] ^= change
                self.lower(BASE + nested(bad), op)
        self.lower(BASE + nested(RAW[:2] + [MASK]), 'SAndB32')
        self.lower(BASE + nested(GROUP[:7] + [0x876bff04, 31]), 'SAndB32')
        # Same PC, missing producer. Neither an earlier SCC nor either
        # half of the original predicate can stand in for a skipped step.
        for index, op in ((7, 'SCmpEqU32'), (8, 'SCselectB64'),
                          (9, 'SLshlB32'), (10, 'VCndmaskB32')):
            bad = GROUP.copy()
            bad[index] = 0x7e0a0281
            self.lower(BASE + nested(bad), op)
        self.lower(BASE + nested(RAW + FIELD + [0x7e0a0281, 0x7e100282, MASK]), 'SAndB32')
        for reg in (0, 1, 4, 5, 106, 107):
            self.lower(BASE + nested(GROUP[:10] + [mov(reg, 129)] + GROUP[10:]), 'SMovB32')
        self.lower(nested(GROUP), 'SLoadDword')

    def test_table_fields(self):
        # Both saved votes remain usable on the bypass, including s[6:7]
        # after the active path replaces it with two arithmetic words.
        alternate = [0x87ea047e, 0xbf860002, 0x7e0a0283, 0xbf820003,
                     0x87ea067e, 0xbf860001, 0x7e0a0284]
        for size, reg, expected in (
                (2, 107, lambda x: 0xabc80000),
                (4, 6, lambda x: (x >> 7) & 127),
                (5, 106, lambda x: ((x >> 7) & 127) << 12),
                (6, 7, lambda x: 0xabc80000 | (((x >> 7) & 127) << 12)),
                (8, 106, lambda x: (x >> 5) & 3),
                (10, 106, lambda x: (12 << 16) + (((x >> 5) & 3) << 4))):
            active = GROUP + TABLE + FIELDS[:size] + [0x7e0a0200 | reg]
            stage = self.lower(TABLE_BASE + nested(active, alternate))
            cases = [(x, expected(x)) for x in (0, 127, 128, 1 << 13, 1 << 14, 0xffffffff)]
            self.check_nested_join(stage, 41, cases, upper=True)

    def test_table_wide(self):
        active = GROUP + TABLE + FIELDS + [WIDE]
        cases = [(index << 5, value) for index, value in enumerate((1, 0xabc, 0x234, 0xfff))]
        for reg in (106, 107):
            stage = self.lower(PAIR + TABLE_BASE + nested(active + [0x7e0a0200 | reg]))
            self.check_nested_join(stage, 3, [(x, y if reg == 106 else 0) for x, y in cases])
        for pair in ([], PAIR[:2], PAIR[2:], PAIR + [mov(72, 52)], PAIR + [mov(73, 52)]):
            self.lower(TABLE_BASE + pair + nested(active), 'SBfeU64')
        for change in (1, 2, 0x100, 0x20000):
            self.lower(PAIR + TABLE_BASE + nested(active[:-1] + [WIDE ^ change]), 'SBfeU64')

    def test_table_select(self):
        prefix = PAIR + TABLE_BASE
        active = GROUP + TABLE + FIELDS + [WIDE, 0x886a6a07, 0xbf068006, 0x85036a03]
        cases = []
        for slot, bits in enumerate((1, 0xabc, 0x234, 0xfff)):
            for field in (0, 1, 127):
                raw = (field << 7) | (slot << 5)
                expected = (0xabc80000 | (field << 12) | bits) if field else 0xabcdef01
                cases.append((raw, expected))
        stage = self.lower(prefix + nested(active + [0x7e0a0203]))
        self.check_nested_join(stage, 3, cases)
        for index, op in ((-3, 'SOrB32'), (-2, 'SCmpEqU32'), (-1, 'SCselectB32')):
            bad = active.copy()
            bad[index] ^= 1
            self.lower(prefix + nested(bad), op)
        # A vector move cannot replace the comparison and reuse stale SCC.
        self.lower(prefix + nested(active[:-2] + [0x7e0a0281, active[-1]]), 'SCselectB32')
        self.lower(prefix + nested(active + [0xe0082000, 0x05000000]), 'BufferLoadFormatXyz')
        self.lower(prefix + nested(active) + [0xbf840001, 0x7e0a0283], 'SCbranchScc0')
        self.lower(prefix + nested(active) + [0x7e0a0203], 'VMovB32')

    def test_table_field_rejections(self):
        def reject(tail, op):
            self.lower(TABLE_BASE + nested(GROUP + TABLE + tail), op)

        for index, change, op in ((0, 1, 'SAndB32'), (0, 0x10000, 'SAndB32'),
                                  (1, 1 << 18, 'SAndB32'), (2, 1, 'SBfeU32'),
                                  (2, 0x10000, 'SBfeU32'), (3, 1, 'SBfeU32'),
                                  (3, 1 << 16, 'SBfeU32'), (4, 1, 'SLshlB32'),
                                  (4, 0x100, 'SLshlB32'), (5, 1, 'SOrB32'),
                                  (6, 1, 'SBfeU32'), (7, 1, 'SBfeU32'),
                                  (8, 1, 'SLshl4AddU32'), (9, 1, 'SLshl4AddU32')):
            bad = FIELDS.copy()
            bad[index] ^= change
            reject(bad, op)
        reject([0x7e0a0281]*2 + FIELDS[2:], 'SBfeU32')
        reject(FIELDS[:2] + [0x7e0a0281]*2 + FIELDS[4:], 'SLshlB32')
        self.lower(TABLE_BASE + nested(GROUP + TABLE[:2] + FIELDS), 'SAndB32')
        active = GROUP + TABLE + FIELDS[:6]
        for reg in (3, 6, 7, 106, 107):
            use = [0x7e0a0200 | reg]
            self.lower(TABLE_BASE + nested(active, use), 'VMovB32')
            self.lower(TABLE_BASE + nested(active) + use, 'VMovB32')
        self.lower(TABLE_BASE + nested(active) + [0xbf840001, 0x7e0a0283], 'SCbranchScc0')

    def test_nested_xyz(self):
        # The mandatory view is always present. A null data1 on either
        # bypass catches speculative reads even if the join hides them.
        for n in range(3):
            use = 0x7e0a0300 + n
            stage = self.lower(XYZ_BASE + nested(XYZ_ARM + XYZ + [use]))
            self.check_nested_join(stage, 3, [(0, 101+n), (1 << 26, 201+n)])
            self.lower(XYZ_BASE + nested(XYZ_ARM + XYZ[:2] + [use, VM_WAIT]), 'VMovB32')
        self.lower(XYZ_BASE + nested(XYZ_ARM + XYZ[:2]), 'SBranch')
        self.lower(XYZ_BASE + nested(XYZ_ARM + XYZ[:2] + [VM_WAIT+1]), 'SWaitcnt')
        self.lower(XYZ_BASE + nested(XYZ_ARM + XYZ, [0x7e0a0302]), 'VMovB32')
        self.lower(XYZ_BASE + nested(XYZ_ARM + XYZ) + [0x7e0a0302], 'VMovB32')

    def test_nested_xyz_coverage(self):
        active = XYZ_ARM + XYZ
        # Same table but no unconditional payload, different offset,
        # different control rewrite, and a narrower mandatory view.
        self.lower(XYZ_BASE[:-3] + nested(active), 'BufferLoadFormatXyz')
        for index, change in ((len(PAIR + TABLE_BASE)+1, 1), (-4, 1), (-3, 0xc0000)):
            prior = XYZ_BASE.copy()
            prior[index] ^= change
            self.lower(prior + nested(active), 'BufferLoadFormatXyz')
        self.lower(XYZ_BASE + [mov(72, 129)] + nested(active), 'BufferLoadFormatXyz')
        for first, second in ((4, 0), (0, 1), (0, 0x100), (0, 0x10000), (0, 1 << 24)):
            bad = [XYZ[0] ^ first, XYZ[1] ^ second, VM_WAIT]
            self.lower(XYZ_BASE + nested(XYZ_ARM + bad), 'BufferLoadFormatXyz')
        self.lower(XYZ_BASE + nested(XYZ_ARM[:-1] + [0x7e0a0281] + XYZ), 'BufferLoadFormatXyz')

    def test_nested_table(self):
        alternate = [0x87ea047e, 0xbf860001, 0x7e0a0283]
        for reg in range(4):
            use = [0x7e0a0200 | reg]
            stage = self.lower(TABLE_BASE + nested(GROUP + TABLE + use, alternate))
            self.assertIn(f'= b1[{reg}];', stage)
            self.lower(TABLE_BASE + nested(GROUP + TABLE, use), 'VMovB32')
            self.lower(TABLE_BASE + nested(GROUP + TABLE) + use, 'VMovB32')
            self.lower(TABLE_BASE + nested(GROUP + TABLE[:2] + use + [LOAD_WAIT]), 'VMovB32')
        self.lower(TABLE_BASE + nested(GROUP + TABLE[:2]), 'SBranch')
        self.lower(TABLE_BASE + nested(GROUP + TABLE[:2] + [LOAD_WAIT | 0x100]), 'SWaitcnt')
        self.lower(TABLE_BASE + nested(GROUP + TABLE + CHOOSE), 'VCndmaskB32')
        self.lower(TABLE_BASE + nested(GROUP + TABLE + TABLE), 'SLoadDwordx4')

    def test_nested_table_rejections(self):
        op, offset, wait = TABLE
        for first, second in ((op+1, offset), (op+256, offset), (op, offset+4),
                              (op, 0xd6000000), (op, 0xfa000000)):
            self.lower(TABLE_BASE + nested(GROUP + [first, second, wait]), 'SLoadDwordx4')
        for reg in (28, 29):
            self.lower(TABLE_BASE + [mov(reg, 128)] + nested(GROUP + TABLE), 'SLoadDwordx4')
        for reg in (106, 107):
            self.lower(TABLE_BASE + nested(GROUP + [mov(reg, 128)] + TABLE), 'SMovB32')
        # A different mandatory table, scale, mask, displacement or width
        # cannot cover the skipped read. Neither can a stale +0 word.
        for index, change in ((3, 0x100), (4, 0x100), (5, 1), (5, 0xc0000), (6, 4)):
            prior = TABLE_BASE.copy()
            prior[index] ^= change
            self.lower(prior + nested(GROUP + TABLE), 'SLoadDwordx4')
        stale = BASE + [mov(52, 129)] + TABLE_BASE[3:]
        self.lower(stale + nested(GROUP + TABLE), 'SLoadDwordx4')
        self.lower(TABLE_BASE + nested(GROUP[:-2] + [0x7e0a0281, 0x7e100282] + TABLE), 'SLoadDwordx4')

    def test_nested_word_rejections(self):
        arm = nested(RAW)
        for prefix in ([], [BASE[0]+1, *BASE[1:]], BASE + [mov(30, 128)], BASE + [mov(31, 128)]):
            self.lower(prefix + arm, 'SLoadDword')
        for change in ([RAW[0]+1, *RAW[1:]], [RAW[0], RAW[1]+4, LOAD_WAIT],
                       [RAW[0]+64, *RAW[1:]]):
            self.lower(BASE + nested(change), 'SLoadDword')
        self.lower(BASE + nested(RAW[:2]), 'SBranch')
        self.lower(BASE + nested(RAW[:2] + [LOAD_WAIT | 0x100]), 'SWaitcnt')
        self.lower(BASE + nested(RAW[:2] + [0x7e0a0204, LOAD_WAIT]), 'VMovB32')
        self.lower(BASE + nested(RAW + [mov(4, 128)]), 'SMovB32')
        # An unrelated uniform VCC or a clobbered half cannot select +4.
        wrong = arm.copy()
        wrong[wrong.index(0x86860005)] -= 1
        self.lower(BASE + wrong, 'SLoadDword')
        self.lower(BASE + nested(RAW, gap=[mov(107, 128)]), 'SCbranchVccz')
        self.lower(BASE + nested(RAW, gap=[mov(106, 128)]), 'SMovB32')

    def test_nested_vm_wait(self):
        # v9 is outstanding at the outer split. The outer fallthrough
        # and inner fallthrough each drain it. The inner skip does not.
        load = [0xe0002000, 0x80020905]
        use = [0x7e0a0309]
        arm = load + nested([VM_WAIT, *use], outer=[VM_WAIT])
        self.check_nested_join(self.lower(arm + [VM_WAIT]), 3)
        self.lower(arm + [VM_WAIT, *use])
        self.lower(arm + use, 'VMovB32')
        self.lower(load + nested([VM_WAIT, *use], use, [VM_WAIT]), 'VMovB32')
        self.lower(load + nested([VM_WAIT, *use]), 'SWaitcnt')
        self.lower(load + nested([VM_WAIT | 1, *use], outer=[VM_WAIT]), 'SWaitcnt')
        self.lower(load + nested(use + [VM_WAIT], outer=[VM_WAIT]), 'VMovB32')
        self.lower(nested([VM_WAIT]), 'SWaitcnt')

    def test_reaching_vote(self):
        arm = branch(QUAD + USE)
        for half in (106, 107):
            self.lower(PRIOR + GT + [mov(half, 128)] + arm, 'SCbranchVccz')
        self.lower(PRIOR + [0x7c080a80] + arm, 'SCbranchVccz')  # varying
        self.lower(PRIOR[:-1] + GT + arm, 'VCmpGtF32')
        self.lower(PRIOR + [mov(48, 129)] + GT + arm, 'SBufferLoadDwordx4')
        self.lower(PRIOR + [GT[0], GT[1]+1] + arm, 'SBufferLoadDwordx4')
        self.lower(PRIOR + GT + branch(QUAD + USE, vote=0xbf870003), 'SBranch')
        # A jump into the load is not an instruction boundary. A join on
        # the wait itself leaves the payload pending when the arms meet.
        self.lower(PRIOR + GT + branch(QUAD + USE, skip=-4), 'SCbranchVccz')
        self.lower(PRIOR + GT + branch(QUAD + USE, skip=-3), 'SBufferLoadDwordx4')

    def test_binding_and_wait(self):
        for reg in range(24, 28):
            self.lower(PRIOR + GT + [mov(reg, 128)] + branch(QUAD + USE), 'SBufferLoadDwordx4')
        # Exact upper bound, then four bytes short, different descriptor,
        # overlapping destination, register offset and unaligned offset.
        self.lower(PRIOR + GT + branch([QUAD[0], PRIOR[1], LOAD_WAIT, *USE]))
        for op, arg in ((QUAD[0], PRIOR[1]+4), (QUAD[0]+2, QUAD[1]),
                        (0xf428060c, QUAD[1]), (QUAD[0], 0x08000020), (QUAD[0], QUAD[1]+2)):
            self.lower(PRIOR + GT + branch([op, arg, LOAD_WAIT, *USE]), 'SBufferLoadDwordx4')
        self.lower(PRIOR + GT + branch(QUAD[:2]), 'SBufferLoadDwordx4')
        self.lower(PRIOR + GT + branch(QUAD[:2] + USE + [LOAD_WAIT]), 'VMovB32')
        self.lower(PRIOR + GT + branch(QUAD[:2] + [LOAD_WAIT | 0x100] + USE), 'SWaitcnt')


if __name__ == '__main__':
    unittest.main()
