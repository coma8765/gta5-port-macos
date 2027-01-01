"""PS5_TEST_SHADER_PROBE=/path/to/probe python3 -B tools/test_shader_1692.py"""
import re
import struct
import subprocess
import unittest

from test_shader_1662 import VCC, compare, restore, save, sdwa, select, sop2
from test_shader_1662 import scalar as scalar_compare
from test_shader_1666 import ZERO, read, scalar, vector, vop3, write
import test_shader_1667 as pixel


def mac(dst, scale):
    op, args = vop3(0x11f, dst, 257, 258)
    return op, args | scale << 27


def arithmetic():
    # WQM keeps at least the invoking lane. A local EXECZ must leave
    # the fallthrough write visible after both exact restores.
    yield (ZERO, 0xbe88047e, 0xbefe0a7e, 0xbe8a047e, 0xbf880001,
           0x7e000281, restore(10), restore(8)), 1
    for x, y in ((0, 0), (0xffffffff, 1), (0x80000000, 0x7fffffff), (0, 0xffffffff)):
        inputs = (*vector(0, x), *vector(1, y))
        yield (*inputs, 0x28000300), max(x, y)
        yield (*inputs, 0x26000300), min(x, y)
        yield (*inputs, 0x24000300), max(x ^ 0x80000000, y ^ 0x80000000) ^ 0x80000000
        yield (*inputs, *vop3(0x36d, 0, 256, 257, 129)), (x + y + 1) & 0xffffffff
        yield (*inputs, *vop3(0x371, 0, 256, 257, 130)), (x & y) | 2
        yield (*inputs, *vop3(0x36f, 0, 256, 257, 130)), ((x << (y & 31)) | 2) & 0xffffffff
        yield (*scalar(6, x), *scalar(7, y), sop2(16, 8, 6, 7), 0x7e000208), x | y
    for src, bit in [(128, 1), (126, 0)]:
        yield (sop2(27, 24, src, 128), *select(24)), bit
        yield (ZERO, 0xbe8c3700 | src, 0x7e000281, restore(12), 0x7e000300), bit
    for r in (4, 28):
        for count, expected in ((32, 0x80000001), (33, 0xc0000000), (63, 0xffffffff)):
            yield (*scalar(r, 0x80000001), sop2(0x22, r, r, 128+count), 0x7e000200 | r), expected
            yield (*vector(r, 3), 0x34000000 | r << 9 | (128+count)), (3 << (count & 31)) & 0xffffffff
        for x, y, carry in ((0x80000000, 1, 1), (0x7fffffff, 2, 1), (2, 3, 0)):
            add = (*scalar(r, x), sop2(0x2e, r, r, 128+y))
            yield (*add, 0x7e000200 | r), (2*x+y) & 0xffffffff
            yield (*add, sop2(10, r, 129, 128), 0x7e000200 | r), carry
        yield (*vector(r, 0x7fc00007), 0x7e0002f9, 0x00160600 | r), 0xffc00007
        yield (*vector(r, 0x12345678), *vector(0, 0xabcdef01),
               0x7e0002f9, 0x00031100 | r), 0xabcd1201
        yield (*vector(r, 0x3f800001), *scalar(6, 0x3f7ffffe), *scalar(7, 0xbf800000),
               *vop3(0x141, 0, 256+r, 6, 7)), 0
        # First MAC computes (2*3 + 1)*2, second reads that result.
        yield (*vector(1, 0x40000000), *vector(2, 0x40400000), *vector(r, 0x3f800000),
               *mac(r, 1), *mac(r, 3), 0x7e000300 | r), 0x41200000


class PixelOperands(unittest.TestCase):
    probe = pixel.PixelTest.probe

    def test_bits(self):
        # Constant-evaluate the actual emitted expressions, without a device.
        source = """#include <bit>
using uint = unsigned;
template<class T> constexpr T max(T a, T b) { return a > b ? a : b; }
template<class T> constexpr T min(T a, T b) { return a < b ? a : b; }
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
"""
        for words, expected in arithmetic():
            stage = self.probe([*words, pixel.FULL, 0])
            body = re.search(r"    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((r\d+),",
                             stage, re.S)
            self.assertIsNotNone(body)
            source += f"static_assert([] {{\n{body[1]}return {body[2]};}}() == {expected}u);\n"
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=source, text=True, check=True)

    def test_turns(self):
        stage = self.probe([*vector(1, 0x3e800000), 0x7e006b01, 0x7e046d01, pixel.FULL, 0])
        self.assertIn("rdna_turn(r0, false)", stage)
        self.assertIn("rdna_turn(r0, true)", stage)
        helper = re.search(r'inline uint rdna_turn\(.*?\n\}', stage, re.S)
        self.assertIsNotNone(helper)
        # A quarter turn must reach sinpi / cospi as a signed half.
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U v) { return std::bit_cast<T>(v); }
constexpr float sinpi(float v) { return v == 0.5f ? 1 : v == -0.5f ? -1 : throw 1; }
constexpr float cospi(float v) { return v == 0.5f || v == -0.5f ? 0 : throw 1; }
""" + helper[0].replace('inline ', 'constexpr ') + '\n'
        for bits, sine, cosine in ((0, 0, 0x3f800000), (0x80000000, 0x80000000, 0x3f800000),
                                   (0x3e800000, 0x3f800000, 0), (0xbe800000, 0xbf800000, 0),
                                   (0x7f7fffff, 0, 0x3f800000), (0xff7fffff, 0, 0x3f800000),
                                   (0x4b000000, 0, 0x3f800000), (0x7f800000, 0xffc00000, 0xffc00000),
                                   (0xff800000, 0xffc00000, 0xffc00000), (0x7f800001, 0x7fc00001, 0x7fc00001)):
            source += f'static_assert(rdna_turn({bits}u, false) == {sine}u);\n'
            source += f'static_assert(rdna_turn({bits}u, true) == {cosine}u);\n'
        subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                       input=source, text=True, check=True)

    def test_class_f32(self):
        prefix = [*vector(1, 0x7f800001), *scalar(4, 0x1f8)]
        suffix = [*select(VCC), pixel.FULL, 0]
        op = sdwa(0x88, 1, 4, 0x86060000)
        stage = self.probe([*prefix, *op, *suffix])
        self.assertIn('rdna_class_f32(r0, 504u)', stage)
        self.assertIn('(p16) ? 1u : 0u', stage)
        helper = re.search(r'inline bool rdna_class_f32\(.*?\n\}', stage, re.S)
        self.assertIsNotNone(helper)
        source = 'using uint = unsigned;\n' + helper[0].replace('inline ', 'constexpr ') + '\n'
        # Exercise opposite signs of NaNs, both zeros and both boundaries
        # between a subnormal, a normal and an infinity.
        cases = ((0x7f800001, 0xffbfffff), (0x7fc00000, 0xffffffff),
                 (0xff800000,), (0xff7fffff, 0x80800000), (0x807fffff, 0x80000001),
                 (0x80000000,), (0,), (1, 0x007fffff), (0x00800000, 0x7f7fffff), (0x7f800000,))
        for index, values in enumerate(cases):
            for bits in values:
                for mask in (0, 0x1f8, 0x3ff, 0xfffffc00, *(1 << i for i in range(10))):
                    expected = 'true' if mask & (1 << index) else 'false'
                    source += f'static_assert(rdna_class_f32({bits}u, {mask}u) == {expected});\n'
        subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                       input=source, text=True, check=True)
        alternate = sdwa(0x88, 1, 4, 0x86060000, 6)
        text = self.probe([*prefix, *alternate, *select(6), pixel.FULL, 0])
        self.assertIn('rdna_class_f32(r0, 504u)', text)
        plain = self.probe([*vector(1, 1), *vector(2, 128), compare(0x88), *suffix])
        self.assertIn('rdna_class_f32(r0, r8)', plain)
        for flags in (0x96060000, 0x86050000, 0x85060000, 0x86061000):
            self.probe([*prefix, *sdwa(0x88, 1, 4, flags), *suffix], reject='VCmpClassF32')
        self.probe([*prefix, *sdwa(0x88, 1, 4, 0x86060000, 7), *suffix], reject='VCmpClassF32')
        self.probe([*vector(1, 1), 0xf4080100, 0xfa000010, *op, *suffix], reject='VCmpClassF32')
        self.probe([0x7e000280, *sdwa(0x88, 2, 4, 0x86060000), 0xbf860001, 0x7e000281,
                    pixel.FULL, 0], reject='SCbranchVccz')

    def test_half_and_cube_bits(self):
        source = "using uint = unsigned;\n"
        prefix = [*vector(4, 0), *vector(5, 0), *vector(6, 0)]
        code = [*prefix, 0x7e001704, *vop3(0x147, 0, 260, 261, 262), pixel.FULL, 0]
        stage = self.probe(code)
        self.assertIn("rdna_half_low(r0, false)", stage)
        self.assertIn("rdna_cube(r0, r8, r16, 3u)", stage)
        for mode, flush in [(0, "true"), (0x40, "false")]:
            text = self.probe(code, {**pixel.state(9), 0x2c0a: mode << 12})
            self.assertIn(f"rdna_half_low(r0, {flush})", text)
        self.probe(code, {**pixel.state(9), 0x2c0a: 1 << 12}, reject="VCubemaF32")
        helpers = re.findall(r"inline (?:bool|uint) rdna_(?:half|cube).*?\n\}", stage, re.S)
        self.assertEqual(len(helpers), 4)
        source += "\n".join(helpers).replace("inline ", "constexpr ") + "\n"
        for bits, expected in ((0, 0), (0x8000, 0x80000000), (1, 0x33800000),
                               (0x03ff, 0x387fc000), (0x0400, 0x38800000),
                               (0xdead3c00, 0x3f800000), (0x7bff, 0x477fe000),
                               (0xfc00, 0xff800000), (0x7c01, 0x7fc02000)):
            source += f"static_assert(rdna_half_low({bits}u, false) == {expected}u);\n"
        source += "static_assert(rdna_half_low(0x8001u, true) == 0x80000000u);\n"
        # Axis ties use Z, Y, X. Check all four outputs on each face.
        for xyz, values in [
                ((3, 2, 1), (0, -1, -2, 6)), ((-3, 2, 1), (1, 1, -2, -6)),
                ((2, 2, 1), (2, 2, 1, 4)), ((2, -2, 1), (3, 2, -1, -4)),
                ((2, 2, 2), (4, 2, -2, 4)), ((2, 2, -2), (5, -2, -2, -4))]:
            args = ", ".join(f"__builtin_bit_cast(uint, {n}.0f)" for n in xyz)
            for op, expected in enumerate(values):
                source += f"static_assert(rdna_cube({args}, {op}) == __builtin_bit_cast(uint, {expected}.0f));\n"
        source += """static_assert(rdna_cube(0u, 0u, 0x80000001u, 3) == 0u);
static_assert(rdna_cube(0x7f800001u, 1u, 2u, 3) == 0x7fc00001u);
static_assert(rdna_cube(0xff7fffffu, 0u, 0u, 3) == 0xff800000u);
"""
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=source, text=True, check=True)

    def test_counted_loops(self):
        # Evaluate generated control flow, including carried values and
        # post-loop consumers. No shader compiler or device is needed.
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
"""
        def expect(program, result, declarations="", loops=1):
            text = self.probe([*program, pixel.FULL, 0])
            body = re.search(r"    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),",
                             text, re.S)
            self.assertIsNotNone(body)
            self.assertEqual(body[1].count("for (;;)"), loops)
            return f"static_assert([] {{ {declarations}\n{body[1]}return {body[2]};}}() == {result}u);\n"
        inc, add = 0x810a810a, 0x4a000081
        for count in (0, 1, 5, 1200):
            pre = [0xbe8a0380, ZERO, 0xb38a0000 | count, 0xbf840003, add, inc, 0xbf82fffb]
            source += expect(pre, count)
            source += expect([*pre, 0x7e00020a], count)
            post = [0xbe8a0380, ZERO, add, inc, 0xb38a0000 | count, 0xbf85fffc]
            source += expect(post, max(count, 1))
        # The comparison uses the old value of the induction register.
        copied = [0xbe8a0381, ZERO, add, 0xbe8b030a, inc, 0xb40b0003, 0xbf85fffb]
        source += expect(copied, 4)
        source += expect([*copied, 0x7e00020b], 4)
        source += expect([*copied, 0x7e00020a], 5)
        # Wait for a single immutable count loaded before the loop. The
        # break checks it before incrementing the actual induction value.
        bounded = [0xbe8a0380, ZERO, 0xf4000300, 0xfa000000,
                   0x810b810a, 0xbf8cc07f, 0xbf0a0c0a, 0xbf840003,
                   add, 0xbe8a030b, 0xbf82fff9]
        for count in (0, 1, 7):
            source += expect(bounded, count, f"uint b0[] = {{{count}u}};")
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=source, text=True, check=True)
        for change in (0x810a800a, 0x810a820a, 0xbe8a0380):
            self.probe([*pre[:-2], change, pre[-1], pixel.FULL, 0], reject="SBranch")
        # The reference sampler returns the coordinate. The loop samples
        # odd coordinates up to a shifted immutable limit. Their sum is n².
        sampled = [0xf4001a8c, 0xfa000000, 0xbf8cc07f, 0x9014816a, 0xbe950380, ZERO, 0x7e080280,
                   0xbf0a1415, 0xbf840008, 0x976a8115, 0x81158115, 0x7e0a0c6a, 0xf09c0108,
                   0x00400804, 0xbf8c3f70, 0x06001100, 0xbf82fff6]
        controls = source.split("static_assert", 1)[0] + """
struct float2 { float x,y; };
struct float4 { float x,y,z,w; };
struct level { float lod; };
struct uint2 { uint x,y; };
struct Texture {
    constexpr uint get_width() const { return 16; }
    constexpr uint get_height() const { return 16; }
    constexpr float4 read(uint2 p, uint) const { return {float(3*p.x + p.y), 0, 0, 0}; }
    constexpr float4 sample(int, float2 uv, level l) const { return {uv.y, uv.x, l.lod, 0}; }
};
constexpr Texture image0{};
constexpr int state0 = 0;
"""
        for size in (0, 1, 2, 7, 18):
            expected, = struct.unpack('<I', struct.pack('<f', float((size // 2)**2)))
            controls += expect(sampled, expected, f"uint b24[] = {{{size}u}};")
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=controls, text=True, check=True)
        for index, word, stop in ((9, 0x97148115, 'SBranch'), (12, 0xf0800108, 'ImageSample'),
                                  (14, 0xbf8c3f71, 'VAddF32')):
            bad = sampled.copy()
            bad[index] = word
            self.probe([*bad, pixel.FULL, 0], reject=stop)
        # The row prefix converts x and reloads y from a fixed seed.
        # Accumulate the integer load and level-zero sample independently.
        grid = [0xf408060a, 0xfa000000, 0xbf8cc07f, pixel.MOV, 0x7e0202f4,
                0xbf0a1a18, 0xbf840012, 0x7e080c18, 0xbe9c0319,
                0xbf0a1b1c, 0xbf84000c, 0x7e0a0c1c, 0x7e040218, 0x7e06021c,
                0x811c811c, 0xf0000108, 0x00000602, 0xf09c0108, 0x00820704,
                0xbf8c3f70, 0x06000d00, 0x06020f01, 0xbf82fff2, 0x81188118, 0xbf82ffec]
        grid_checks = controls.split("static_assert", 1)[0] + """
constexpr bool operator<(uint2 a, uint2 b) { return a.x < b.x && a.y < b.y; }
constexpr bool all(bool b) { return b; }
struct Sample {
    float bias = 0;
    constexpr float4 sample(int, float2 uv, level l) const {
        return {uv.x + 4*uv.y + l.lod + bias, 0, 0, 0};
    }
};
constexpr bool rdna_compare(uint a, uint b, uint op) {
    return op == 4 && as_type<float>(a) > as_type<float>(b);
}
constexpr Sample image1{};
constexpr int state1 = 0;
"""
        # Compare the independent accumulators into a replacement pair.
        # On zero trips the initial values decide the vote.
        vote = [*sdwa(4, 0, 1, 0x06060000, 6), 0xbeea0406, ZERO, 0xbf860001]
        # A direct prefix is bound independently of the vote. Only the
        # selected indices may be touched, even on either zero-trip edge.
        grid_checks += """
struct CheckedWords {
    uint first, second;
    constexpr uint operator[](uint index) const {
        if (index != first && index != second) throw "skipped read";
        return 100 + index;
    }
};
"""
        prefix = [0xf4200786, 0xfa000008, 0xbf8cc07f]
        first = [0xbf860003, 0xf4200706, 0xfa000004, 0xbf820002, 0xf4200706, 0xfa000008]
        second = [0xbf860003, 0xf4201a86, 0xfa00000c, 0xbf820002, 0xf4201a86, 0xfa000010]
        extend = [0xf4200786, 0xfa000014, 0xbf8cc07f]
        choose = [*grid, *prefix, *vote[:-1], *first, 0x87ea067e, *second]
        drain = [0xbf8cc07f]
        for x0, y0, x1, y1 in ((2, 0, 3, 1), (2, 1, 2, 5), (1, 3, 4, 3), (3, 2, 1, 0),
                               (0, 0, 1, 1), (2, 1, 5, 6), (0xffffffff, 0, 1, 1)):
            loads, samples = 1, 2
            for x in range(x0, x1):
                for y in range(y0, y1):
                    loads += 3*x + y
                    samples += x + 4*y
            data = f"uint b20[] = {{{x0}u, {y0}u, {x1}u, {y1}u}};"
            for suffix, value in (([], loads), ([0x7e000301], samples)):
                bits, = struct.unpack('<I', struct.pack('<f', value))
                grid_checks += expect(grid + suffix, bits, data, loops=2)
            grid_checks += expect([*grid, *vote, 0x7e000281], int(loads > samples), data, loops=2)
            grid_checks += expect([*grid, 0x7e000218], max(x0, x1), data, loops=2)
            index = 1 if loads > samples else 2
            checked = data + f" CheckedWords b12{{{index}, {index+2}}};"
            for move, value in ((0x7e00021c, index), (0x7e00026a, index+2)):
                grid_checks += expect([*choose, *drain, *extend, move], 100+value, checked, loops=2)
        # Isolate wait failures with a sufficient prefix, then remove
        # only the later range extension while retaining the full wait.
        single = [*grid, *prefix, *vote[:-1], *first]
        self.probe([*single, *drain, 0x7e00021c, pixel.FULL, 0])
        # Saving EXEC alone does not narrow it. Keep its pair protected.
        self.probe([0xbea0047e, *single, *drain, restore(32), 0x7e00021c, pixel.FULL, 0])
        alias = first.copy()
        alias[1] = alias[4] = 0xf4200806
        self.probe([0xbea0047e, *grid, *prefix, *vote[:-1], *alias, *drain,
                    restore(32), 0x7e00021c, pixel.FULL, 0], reject="at byte")
        for suffix in ([], [0xbf8cc17f], [0x879c067e, *drain]):
            self.probe([*single, *suffix, 0x7e00021c, pixel.FULL, 0], reject="at byte")
        self.probe([*choose, *drain, 0x7e00021c, pixel.FULL, 0], reject="at byte")
        self.probe([*grid, *vote[:-1], *first, *drain, 0x7e00021c, pixel.FULL, 0],
                   reject="unproven pixel scalar read path")
        self.probe([*grid, *prefix, *scalar(12, 0), *vote[:-1], *first, *drain,
                    0x7e00021c, pixel.FULL, 0], reject="unproven pixel scalar read path")
        for pos, word in ((1, 0xf4200746), (2, 0xfa000005), (3, 0xbf820001),
                          (4, 0xf4200704), (5, 0xfa000010)):
            bad = first.copy()
            bad[pos] = word
            self.probe([*grid, *prefix, *vote[:-1], *bad, *drain, 0x7e00021c,
                        pixel.FULL, 0], reject="at byte")
        # Identical raw descriptor loads still lead to distinct exact
        # child spans. Neither arm authorizes binding the skipped child.
        # Hold all scalar inputs fixed. At (2,0) the load sum is 7 and
        # the sample sum is 4 or 8. Empty rows retain the seeds 1 and 2.
        for end, bias, expected in ((3, 0, 1), (3, 4, 0), (2, 0, 0), (2, 4, 0)):
            data = f"uint b20[] = {{2,0,{end},1}}; Sample image1{{{bias}}};"
            grid_checks += expect([*grid, *vote, 0x7e000281], expected, data, loops=2)
        raw = [0xf4080706, 0xfa000000, *drain, 0xf420078e]
        for prior in ([], prefix):
            before = [*grid, *prior, *vote[:-1], 0xbf860006]
            self.probe([*before, *raw, 0xfa000004, 0xbf820005,
                        *raw, 0xfa000008, *drain, 0x7e00021e, pixel.FULL, 0],
                       reject=f"unproven pixel scalar read path at byte {4*len(before)}")
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=grid_checks, text=True, check=True)
        # A varying seed survives both empty paths and can change a vote
        # even if every image coordinate remains uniform.
        varying = grid.copy()
        varying[3] = 0x7e000302  # position.x
        self.probe([*varying, *vote, 0x7e000281, pixel.FULL, 0], reject="SCbranchVccz")
        self.probe([*grid, *vote[:-1], 0xbeeb0380, vote[-1], ZERO, pixel.FULL, 0],
                   reject="SCbranchVccz")
        self.probe([*grid, *vote[:-1], 0xbf860002, 0xf4000300, 0xfa000000, pixel.FULL, 0],
                   reject="unproven pixel scalar read path")
        # Cross-scope skips, stale seed, changed outer counter, missing
        # waits, overwritten image/sampler, implicit LOD and non-unit step.
        for index, word in ((6, 0xbf840010), (10, 0xbf84000e), (8, 0xbe9c0318),
                            (14, 0x81188118), (19, 0xbf8c3f71), (2, 0xbf800000),
                            (19, 0x7e100280), (17, 0xf0800108),
                            (23, 0x81188218), (22, 0xbf82fff1)):
            bad = grid.copy()
            bad[index] = word
            self.probe([*bad, pixel.FULL, 0], reject="at byte")
        # Use a descriptor word as the row counter without disturbing
        # the coordinates or the two back edges.
        for reg in (0, 8, 16):
            bad = grid.copy()
            bad[8] = 0xbe800319 | reg << 16
            bad[9] = 0xbf0a1b00 | reg
            bad[11] = 0x7e0a0c00 | reg
            bad[13] = 0x7e060200 | reg
            bad[14] = 0x81008100 | reg << 16 | reg
            self.probe([*bad, pixel.FULL, 0], reject="at byte")
        # A zero-trip path cannot initialize a load result for export.
        self.probe([*grid, 0x7e000306, pixel.FULL, 0], reject="VMovB32")
        # Both scalar arms run a finite post-test loop. Each iteration
        # samples the old coordinate, advances it, then samples again.
        # Overwrite the outer induction register after saving its value.
        def arm(count, extra=()):
            body = [0xbe9e0381, *extra,
                    0xf09c0108, 0x00400804, 0x060a0af2,
                    0xf09c0108, 0x00400904, 0xbf8c3f71, 0x06001100,
                    0xbf8c3f70, 0x06001300, 0x81158115, 0xb3950000 | count]
            return [0xbe950380, *body, 0xbf850000 | (-(len(body)+1) & 65535)]

        def nested(left, right, trips, choice):
            header = [*sdwa(13, 128, 20, 0x86860000), 0xbe9f031e,
                      0xbf860001 + len(left), *left, 0xbf820000 + len(right),
                      *right, 0x811e811f, 0xb39f0000 | (trips-1)]
            return [ZERO, 0x7e080280, 0x7e0a0280, 0xbe9e0380, *scalar(20, choice << 30),
                    *header, 0xbf850000 | (-(len(header)+1) & 65535)]

        controls += """
constexpr bool rdna_compare(uint a, uint b, uint op) { return op == 13 && a != b; }
"""
        for trips in (1, 3):
            for choice in (0, 1):
                total = coord = 0
                for _ in range(trips):
                    for _ in range(1 if choice else 3):
                        total += coord
                        coord += 1
                        total += coord
                expected, = struct.unpack('<I', struct.pack('<f', float(total)))
                program = nested(arm(1), arm(3), trips, choice)
                controls += expect(program, expected, loops=3)
                coordinate, = struct.unpack('<I', struct.pack('<f', float(coord)))
                controls += expect([*program, 0x7e000305], coordinate, loops=3)
                controls += expect([*program, 0x7e00021f], trips-1, loops=3)
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=controls, text=True, check=True)
        # Corrupt the saved counter, sampler, image or inner counter.
        for extra in ([0xbe9f0380], [0xbe880380], [0xbe800380], [0xbe950380]):
            self.probe([*nested(arm(1, extra), arm(3), 2, 1), pixel.FULL, 0], reject='at byte')
        # Implicit derivatives, late waits, negative bound and a latch
        # skipping the first instruction all fall outside the proof.
        for index, word in ((2, 0xf0800108), (7, 0xbf8c3f72), (9, 0xbf8c3f71),
                            (-2, 0xb395ffff), (-1, arm(1)[-1] + 1)):
            bad = arm(1)
            bad[index] = word
            self.probe([*nested(bad, arm(3), 2, 1), pixel.FULL, 0], reject='at byte')
        broken = nested(arm(1), arm(3), 2, 1)
        broken[-2] = 0xb39fffff
        self.probe([*broken, pixel.FULL, 0], reject='at byte')
        # A mask selected in an iteration is usable before the back edge.
        # It is deliberately unavailable after the last iteration.
        mask = [0xbe8a0380, ZERO, 0x876a830a, inc, 0xbf066a81, 0x858c807e,
                0xbf0a840a, *select(12), 0xbf85fff8]
        self.probe([*mask, pixel.FULL, 0])
        self.probe([*mask, *select(12), pixel.FULL, 0], reject="VCndmaskB32")
        # A skipped loop cannot initialize a temporary for the caller.
        self.probe([*pre[:4], 0x7e080281, *pre[5:], 0x7e000304, pixel.FULL, 0], reject="VMovB32")
        self.probe([*post[:-1], 0xbf068180, 0xbf85fffb, pixel.FULL, 0], reject="SCbranchScc1")
        self.probe([*post[:-1], 0xbf85ffff, pixel.FULL, 0], reject="SCbranchScc1")
        self.probe([*bounded[:2], *bounded[4:6], 0xbf0a020a, *bounded[7:], pixel.FULL, 0],
                   reject="SCbranchScc0")
        self.probe([*bounded[:5], 0xbf8c3f70, *bounded[6:], pixel.FULL, 0],
                   reject="SCmpLtU32")

    def test_unbounded_float_loops(self):
        # A scalar buffer load proves uniformity, but gives no range for r.
        # Check the actual generated update at a finite fixed point before
        # asking the translator to reject a back edge with that input domain.
        load = [0xf4200506, 0xfa000000, 0xbf8cc07f]
        negative = [0x7e1202f9, 0x00960614]  # c = -r
        step = 0x061212f2  # c += 1.0f
        text = self.probe([*load, *negative, step, 0x7e000309, pixel.FULL, 0])
        body = re.search(r"    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),",
                         text, re.S)
        self.assertIsNotNone(body)
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
constexpr float advance(float radius) {
    uint b12[] = {as_type<uint>(radius)};
""" + body[1] + "return as_type<float>(" + body[2] + ");\n}\n"
        source += """
static_assert(advance(2.0f) == -1.0f);
static_assert(advance(0x1p25f) == -0x1p25f);
static_assert(advance(-0x1p24f) == 0x1p24f);
constexpr float inf = as_type<float>(0x7f800000u);
constexpr float nan_input = as_type<float>(0x7fc00000u);
static_assert(advance(inf) == -inf);
static_assert(!(0.0f > -nan_input) && !(nan_input >= -nan_input));
"""
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=source, text=True, check=True)

        # The same memory operations work without a back edge. Test both
        # an overlapping index/result and a separate result register.
        setup = [ZERO, 0x7e080280, 0x7e0a0280]
        for dst in (6, 8):
            reads = [0x7e0c0281, 0xe0002000, 0x80020006 | dst << 8,
                     0xf0000108, 0x00000704, 0xbf8c3f70, 0x3e000f00 | dst]
            self.probe([*setup, *reads, pixel.FULL, 0])
            self.probe([*setup, *reads[:-2], reads[-1], pixel.FULL, 0], reject="VMacF32")
            # Both predicates remain true at c = -2^25, r = 2^25.
            # Starting at one also stalls at +2^24 for an inclusive bound.
            for init, test in ((negative, compare(4, 128, 9)),  # 0 > c
                               (negative, compare(6, 20, 9)),   # r >= c
                               ([0x7e1202f2], compare(6, 20, 9))):
                for update in (step, 0x06121280):  # +1 or unchanged
                    arm = [update, *reads]
                    exit_branch = 0xbf860000 | (len(arm) + 1)
                    back = 0xbf820000 | (-(len(arm) + 3) & 0xffff)
                    result = self.probe([*setup, *load, *init, test, exit_branch, *arm, back,
                                         pixel.FULL, 0], reject="BufferLoadFormatX")
                    for phase in ("ir32", "ir64"):
                        self.assertIn(f"\t{phase}\tok\t", result)

    def test_cmpx_nested_restore(self):
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
struct Position { float x; };
"""
        # v0 is both an operand and the masked destination. An outer
        # position predicate independently excludes the lane at x == 0.
        begin = [0xbe98047e, 0xbefe0a7e, compare(0xc5, 128, 2), save(6, VCC), 0xbe8a047e]
        end = [restore(10), restore(6), restore(24), pixel.FULL, 0]
        for op, predicate in [(0x11, lambda a, b: a < b), (0x14, lambda a, b: a > b),
                              (0x1c, lambda a, b: not a <= b), (0x1e, lambda a, b: not a < b)]:
            for a, b in [(-1., 1.), (1., 1.), (1., -1.), (-0., 0.),
                         (float('nan'), 1.), (1., float('nan'))]:
                x, y = struct.unpack('<II', struct.pack('<ff', a, b))
                if op in (0x1c, 0x1e):
                    operands = [*vector(0, x), *scalar(4, y)]
                    cmpx = [compare(op, 249, 4), 0x86060000]
                else:
                    operands = [*vector(0, x), *vector(1, y)]
                    cmpx = [compare(op, 256, 1)]
                stage = self.probe([*operands, *begin, *cmpx, 0xbf880001, 0x7e000281, *end])
                if 'rdna_compare' not in source:
                    helper = re.search(r'inline uint rdna_order.*?\n}\ninline bool rdna_compare.*?\n}', stage, re.S)
                    source += helper[0].replace('inline', 'constexpr') + '\n'
                body = re.search(r'    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),',
                                 stage, re.S)
                for active in (0, 1):
                    expected = 1 if active and predicate(a, b) else x
                    source += (f'static_assert([] {{ Position position{{{active}}};\n{body[1]}'
                               f'return {body[2]} == {expected}u; }}());\n')
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=source, text=True, check=True)

        cmpx = compare(0x11, 128, 0)
        for arm, reason in [
            ([cmpx, 0xbf880002, ZERO], 'VCmpxLtF32'),
            ([cmpx, 0xbf880001, 0xbe8a0380], 'SMovB32'),
            ([cmpx, 0xbf880001, 0xbe8b0380], 'SMovB32'),
            ([cmpx, 0xbf880001, 0xbefe0a7e], 'SWqmB64'),
            ([cmpx, 0xbf880002, 0xf4080000, 0xfa000020], 'unproven pixel scalar read'),
            ([cmpx, 0xbf880002, 0xbf860001, ZERO], 'SCbranchVccz'),
            ([cmpx, 0xbf880001, restore(10)], 'SMovB64'),
        ]:
            self.probe([ZERO, *begin, *arm, *end], reject=reason)

    def test_cmpx_image_restore(self):
        before = [0xbe98047e, 0xbefe0a7e, *vector(0, 0x40000000)]
        arm = [0x7c3de4f9, 0x86060002, 0xbf880004, 0x7e080280, 0x7e0a0280,
               0xf0000108, 0x00000004, restore(24), 0xbf8c3f70]
        def fixture(bits, instructions):
            return [*before, *vector(2, bits), *instructions, pixel.FULL, 0]

        # A generated one-texel source tracks whether the access happens.
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
struct uint2 { uint x,y; };
constexpr bool operator<(uint2 a, uint2 b) { return a.x<b.x && a.y<b.y; }
constexpr bool all(bool a) { return a; }
struct float4 { float x,y,z,w; };
struct Image {
    uint reads{};
    constexpr uint get_width() { return 1; }
    constexpr uint get_height() { return 1; }
    constexpr float4 read(uint2, uint) { ++reads; return {4.0f,0,0,0}; }
};
"""
        def cases():
            for bits in (0x3f000000, 0x3f800000, 0x40000000, 0x7fc00000):
                take = bits != 0x3f000000  # equal, greater or unordered
                yield fixture(bits, arm), take, 0x40000000
                # The local save and comparison source can each use VCC,
                # but never at the same time. Keep the outer save live.
                for pair, rhs, lhs in [(16, VCC, 1), (VCC, 8, 0)]:
                    code = [*before, *vector(lhs, bits), *scalar(rhs, 0x3f800000),
                            0xbe80047e | pair << 16, compare(0x1e, 249, rhs), 0x86060000 | lhs,
                            *arm[2:7], restore(pair), arm[8], restore(24), pixel.FULL, 0]
                    yield code, take, bits if lhs == 0 else 0x40000000

        for code, take, previous in cases():
            stage = self.probe(code)
            if 'rdna_compare' not in source:
                helper = re.search(r'inline uint rdna_order.*?\n}\ninline bool rdna_compare.*?\n}', stage, re.S)
                self.assertIsNotNone(helper)
                source += helper[0].replace('inline', 'constexpr') + '\n'
            body = re.search(r'    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),',
                             stage, re.S)
            self.assertIsNotNone(body)
            expected = 0x40800000 if take else previous
            source += (f'static_assert([] {{ Image image0;\n{body[1]}return image0.reads == {int(take)}u'
                       f' && {body[2]} == {expected}u;}}());\n')
        subprocess.run(["clang++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=source, text=True, check=True)
        for index, word in [(1, 0x86060030), (2, 0xbf880003), (3, 0xbe990380), (4, 0xbf800000),
                            (7, restore(26)), (8, 0xbf8c3f71), (8, 0xbf800000)]:
            bad = arm.copy()
            bad[index] = word
            self.probe(fixture(0, bad), reject='VCmpxNltF32')

        nested = [0xbe8a047e, *arm[:7], restore(10), arm[8], restore(24)]
        for index, word, reason in [
            (1, compare(0x1e, 249, 10), 'scalar'),
            (3, 0xbf880003, 'VCmpxNltF32'),
            (4, 0xbe8b0380, 'SMovB32'),
            (6, 0xf0800108, 'ImageSample'),
            (8, restore(12), 'VCmpxNltF32'),
            (9, 0xbf8c3f71, 'SWaitcnt'),
            (9, 0x7e020300, 'VMovB32'),
            (9, 0xbf800000, 'SNop'),
        ]:
            bad = nested.copy()
            bad[index] = word
            self.probe(fixture(0, bad), reject=reason)

    def test_layout(self):
        for address, center, z in ((0x702, 0, 4), (0x703, 2, 6), (0x72a, 5, 9)):
            linear = address == 0x72a
            regs = {**pixel.state(9), 0xa1b3: 0x720 if linear else 0x702, 0xa1b4: address,
                    0xa1b6: 1, 0xa191: 0}
            code = [0xbefc0308, 0xc8300000 | center, 0xc8310000 | (center+1),
                    *vop3(0x141, 0, 256+z, 4, 5), pixel.FULL, 0x0c000000]
            stage = self.probe(code, regs, {0: 1})
            self.assertIn("as_type<uint>(position.z)", stage)
            mul = self.probe([0x10000004 | z << 9, pixel.FULL, 0], regs)
            self.assertIn("as_type<uint>(position.z)", mul)
            self.assertIn("user_data[4]", mul)
            self.assertIn("center_no_perspective" if linear else "center_perspective", stage)
            self.probe(code, {**regs, 0xa1b3: regs[0xa1b3] & ~0x400}, {0: 1}, "undefined v")
            self.probe([*code[:1], code[1]+1, *code[2:]], regs, {0: 1}, "at byte 4")
        self.probe([0x10000804, pixel.FULL, 0], reject="undefined v4")
        self.probe([*vector(1, 0), *vector(2, 0), *mac(0, 1), pixel.FULL, 0], reject="undefined v0")
        self.probe([0x10000804, pixel.FULL, 0], {**pixel.state(9), 0xa1b3: 0x702, 0xa1b4: 0x302},
                   reject="unsupported_pixel_inputs")

    def test_spills(self):
        # Save EXEC, spill both halves, reuse the entire pair for a load,
        # then restore through a different pair.
        prefix = (0xbe84047e, 0xbefe0a7e, *write(3, 5), *write(2, 4),
                  0xf4280100, 0xfa000010, 0xbf8cc07f)
        suffix = (*read(3, 11), ZERO, *read(2, 10), 0xbefe040a, pixel.FULL, 0)
        self.probe([*prefix, *suffix])
        for bad in ((*vector(8, 1), *read(3, 11)), write(3, 130), read(2, 10),
                    (*read(3, 11), *scalar(11, 0)), (*read(3, 11), *read(2, 12))):
            self.probe([*prefix, *bad, *suffix], reject="unsupported pixel")
        # Neither a stale spill nor one half of a clobbered VCC is a definition.
        self.probe([*write(0, 129), ZERO, 0x7e100300, *read(0), pixel.FULL, 0], reject="at byte 16")
        self.probe([ZERO, 0x7c0600f0, sop2(0x22, 107, 129, 129), 0x02020080, pixel.FULL, 0],
                   reject="at byte 12")
        self.probe([*write(37, 129), ZERO, pixel.FULL, 0], reject="wave size")

    def test_registered_lane_width(self):
        for width, control in ((0, {}), (32, {0xa1b6: 0x8000}), (64, {0xa1b6: 0})):
            regs = {**pixel.state(9), **control}
            for lane in (0, 31, 32, 63):
                code = [*write(lane, 129), *read(lane, 6), 0x7e000206, pixel.FULL, 0]
                self.probe(code, regs, reject="wave size" if lane >= 32 and width != 64 else None)
            # Identical code with a changed registration must not reuse a width.
            pair = [*write(1, 127), ZERO, *write(0, 126), *read(0, 10), *read(1, 11),
                    0xbefe040a, pixel.FULL, 0]
            self.probe(pair, regs, reject="wave size" if width != 64 else None)
        self.probe([*write(0, 129), *write(32, 130), *read(0, 6), 0x7e000206, pixel.FULL, 0], regs)
        for bad in ([*write(1, 127), *write(1, 126)], [*write(1, 127), *write(1, 129)],
                    [*write(1, 127), *write(0, 126), *read(0, 10), *read(1, 13)],
                    [*write(1, 127), *write(0, 126), *read(0, 10), *read(0, 10)],
                    [*write(1, 127)], [*write(0, 126)]):
            self.probe([*bad, ZERO, pixel.FULL, 0], regs, reject="unsupported pixel")

    def test_orn_exec(self):
        cmp = compare(0xc5, 128, 2)  # position.x != 0
        orn = sop2(0x17, 4, VCC, 126)
        begin = [0xbe88047e, 0xbefe0a7e]
        end = [restore(8), pixel.FULL, 0]
        # Overwrite VCC before consuming the snapshot. The helper lanes
        # participate in WQM even when the entry coverage is a single bit.
        code = [*begin, cmp, orn, 0xbeea0480, *select(4), *end]
        for width in (32, 64):
            regs = {**pixel.state(9), 0xa1b3: 0x302, 0xa1b4: 0x302,
                    0xa1b6: 0x8000 if width == 32 else 0}
            stage = self.probe(code, regs)
            body = re.search(r'    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),',
                             stage, re.S)
            self.assertIsNotNone(body)
            source = """#include <bit>
#include <initializer_list>
using uint = unsigned;
using Mask = unsigned long long;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
constexpr uint run(float x) {
    struct { float x; } position{x};
""" + body[1] + 'return ' + body[2] + ';}\n'
            source += f'constexpr uint width = {width};\n' + """
static_assert([] {
    constexpr Mask full = ~Mask(0) >> (64 - width);
    for (Mask coverage : {Mask(0), Mask(1), Mask(1) << (width-1), full}) {
        Mask exec = 0;
        for (uint i = 0; i < width; i += 4)
            if (coverage & (15ull << i)) exec |= 15ull << i;
        for (Mask vcc : {Mask(0), 0x5aa55aa5a55aa55aull, full}) {
            Mask expected = ((vcc & exec) | ~exec) & full;
            for (uint i = 0; i < width; ++i)
                if ((exec >> i) & 1)
                    if (run(float((vcc >> i) & 1)) != ((expected >> i) & 1)) return false;
        }
    }
    return true;
}());
"""
            subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                           input=source, text=True, check=True)

        suffix = [*select(4), pixel.FULL, 0]
        self.check_quad(self.probe([cmp, orn, *suffix]))
        self.probe([orn, *suffix], reject='SOrn2B64')
        self.probe([cmp, save(6, VCC), cmp, restore(6), orn, *suffix], reject='SOrn2B64')
        for word in (0xbeea0380, 0xbeeb0380):
            self.probe([cmp, word, orn, *suffix], reject='SOrn2B64')
        for word in (0xbe840380, 0xbe850380):
            self.probe([cmp, orn, word, *suffix], reject='VCndmaskB32')
        self.probe([cmp, *begin, orn, *select(4), *end], reject='SOrn2B64')
        self.probe([cmp, save(6, VCC), orn, restore(6), *suffix], reject='SOrn2B64')
        for bad in (sop2(0x17, 4, 126, VCC), sop2(0x17, 5, VCC, 126),
                    sop2(0x16, 4, VCC, 126)):
            self.probe([cmp, bad, *suffix], reject='SOrn2')
        # Even a uniform zero VCC leaves inactive bits unknown to a lane.
        uniform = [ZERO, *begin, 0xbeea0480, orn]
        self.probe([*uniform, 0xbf840001, ZERO, *end], reject='SCbranchScc0')
        self.probe([*uniform, 0xbeea0404, 0xbf860001, ZERO, *end], reject='SCbranchVccz')
        self.probe([*uniform, 0xbf068180, 0xbf840001, ZERO, *end])
        # A checked nonempty return does not authorize a second iteration.
        loop = [0xbf880005, cmp, orn, 0xbf880002, ZERO, 0xbf82fffa]
        self.probe([*begin, 0xbe8a047e, *loop, restore(10), *end], reject='at byte 24')

    def test_whole_wave_vcc(self):
        begin = [ZERO, 0xbe88047e, 0xbefe0a7e, *scalar(4, 0x40000000)]
        end = [0x7e000281, restore(8), pixel.FULL, 0]
        # float(s5) < 1.0 / as_float(s4) on every active lane. Save the
        # result, overwrite VCC and replace it from the saved pair.
        calc = [0x7e065404, 0x7e080a05, compare(1, 260, 3)]
        replace = [0xbe86046a, 0xbeea0480, 0xbeea0406]
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
constexpr bool rdna_compare(uint a, uint b, uint op) {
    return op == 1 && as_type<float>(a) < as_type<float>(b);
}
"""
        for width in (32, 64):
            regs = {**pixel.state(9), 0xa1b3: 0x302, 0xa1b4: 0x302,
                    0xa1b6: 0x8000 if width == 32 else 0}
            for value in (0xffffffff, 1):
                prefix = [*begin, *scalar(5, value), *calc]
                for branch in (0xbf860001, 0xbf870001):
                    stage = self.probe([*prefix, *replace, branch, *end], regs)
                    body = re.search(r'    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),',
                                     stage, re.S)
                    self.assertIsNotNone(body)
                    expected = int((value == 0xffffffff) == (branch == 0xbf860001))
                    source += f"static_assert([] {{\n{body[1]}return {body[2]};}}() == {expected}u);\n"

            # position.x can vary across active lanes. A copied comparison
            # cannot supply a vote. Nor can an incomplete replacement pair.
            prefix = [*begin, *scalar(5, 1), *calc]
            varying = compare(0xc5, 128, 2)
            for tail in ([varying, *replace], [0xbeeb0380], [0x7e060302, calc[-1]],
                         [0x7e065502, *calc[1:]], [0x7e080b02, calc[-1]]):
                self.probe([*prefix, *tail, 0xbf860001, *end], regs, reject='SCbranchVccz')
            # At the loop limit in #1979, the gate is ~EXEC. All active
            # bits are zero even when an inactive bit keeps VCC nonempty.
            gate = [scalar_compare(4, 131, 131), sop2(11, VCC, 126, 128),
                    sop2(23, 6, VCC, 126), 0xbeea0406]
            self.probe([*begin, *gate, 0xbf860001, *end], regs, reject='SCbranchVccz')
        subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                       input=source, text=True, check=True)

    def test_wqm_execz(self):
        begin = [ZERO, 0xbe88047e, 0xbefe0a7e, 0xbe8a047e]
        end = [restore(10), restore(8), pixel.FULL, 0]
        load = [0xf4280100, 0xfa000010]
        wait = 0xbf8cc07f
        # The branch cannot skip a read or its wait on a live WQM path.
        body = [*load, wait, 0x7e000204]
        live = self.probe([*begin, 0xbf880004, *body, *end])
        self.assertIn('b0[4]', live)
        self.probe([*begin, 0xbf880003, *load, 0x7e000204, *end], reject='dataflow')
        # An explicitly empty inner guard skips both operations. A skipped
        # wait cannot discharge a read issued before the guard.
        empty = [save(6, 128), 0xbf880003, *load, wait, restore(6)]
        skipped = self.probe([*begin, 0xbf880006, *empty, *end])
        self.assertNotIn('b0[', skipped)
        self.assertIn('uint4(r0, r0, r0, r0)', skipped)
        self.probe([*begin, *load, 0xbf880005, save(6, 128), 0xbf880001, wait,
                    restore(6), 0x7e000204, *end], reject='dataflow')
        # Nonempty WQM says nothing about membership after a varying compare.
        self.probe([*begin, 0xbf880007, compare(0xc5, 128, 2), save(6, VCC),
                    0xbf880003, *load, wait, restore(6), *end], reject='unproven pixel scalar read')
        for arm, reason in (
            ([0xbf88ffff, ZERO], 'SCbranchExecz'),
            ([0xbf880001, *vector(0, 7)], 'SCbranchExecz'),
            ([0xbf880002, ZERO], 'SCbranchExecz'),
            ([0xbf880001, 0xbe8a0380], 'SMovB32'),
            ([0xbf880001, 0xbe8b0380], 'SMovB32'),
            ([0xbf880002, restore(10), 0xbe8a047e], 'SMovB64'),
            ([0xbf880001, ZERO, restore(12)], 'SCbranchExecz'),
        ):
            with self.subTest(arm=arm):
                self.probe([*begin, *arm, *end], reject=reason)
        self.probe([*begin[:-1], 0xbf880001, ZERO, *end], reject='SCbranchExecz')

        # A second EXECZ proves a nonempty return, never a complete loop.
        # Check the first stop to distinguish that proof from a blanket skip.
        loop = [0xbf880004, ZERO, 0xbf880002, ZERO, 0xbf82fffb]
        self.probe([*begin, *loop, *end], reject='at byte 24')
        for index, word in [(1, 0xbf820001), (1, 0xbf820002), (2, 0xbf800000),
                            (2, 0xbf880001), (3, restore(10))]:
            bad = loop.copy()
            bad[index] = word
            self.probe([*begin, *bad, *end], reject='at byte 16')

    def check_quad(self, stage):
        body = re.search(r'    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),',
                         stage, re.S)
        self.assertIsNotNone(body)
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
struct Position { float x; };
constexpr uint lane(Position position) {
""" + body[1] + 'return ' + body[2] + ';}\n'
        source += """
constexpr uint quad(float a, float b, float c, float d) {
    return lane({a}) | lane({b}) << 1 | lane({c}) << 2 | lane({d}) << 3;
}
static_assert(quad(0,0,0,0) == 0);
static_assert(quad(1,0,2,0) == 5);
static_assert(quad(1,2,3,4) == 15);
"""
        subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                       input=source, text=True, check=True)

    def test_nested_exec_copies(self):
        # The write after both local restores still sees the narrowed EXEC.
        # Compare the emitted select against empty, mixed and full quads.
        begin = [ZERO, 0xbe88047e, 0xbefe0a7e]
        arm = [0xbeea047e, 0xbe8a047e, restore(10), restore(VCC), 0x7e000281]
        inner = [compare(0xc5, 128, 2), save(6, VCC), 0xbf880005, *arm, restore(6)]
        for words in (inner, [0xbe8c047e, 0xbf880009, *inner, restore(12)]):
            stage = self.probe([*begin, *words, restore(8), pixel.FULL, 0])
            self.check_quad(stage)

        # An outer copy can span a complete inner region. A known empty
        # EXEC skips the local save and its matching restore together.
        empty = [*begin, 0xbe8a047e, save(6, 128), 0xbf880003, 0xbeea047e,
                 0x7e000281, restore(VCC), restore(6), restore(10), restore(8), pixel.FULL, 0]
        self.assertIn('uint4(r0, r0, r0, r0)', self.probe(empty))

        # Only the original restore ends helper execution.
        shuffle = [0x7e0002fa, 0xff08e400]
        stage = self.probe([*begin, 0xbe8a047e, restore(10), *shuffle, restore(8), pixel.FULL, 0])
        self.assertIn('quad_shuffle(r0,', stage)
        self.probe([*begin, 0xbe8a047e, restore(10), restore(8), *shuffle, pixel.FULL, 0],
                   reject='VMovB32')

    def test_guarded_quad_reentry(self):
        wqm = 0xbefe0a7e
        begin = [0xbe98047e, wqm, pixel.MOV, compare(0xc5, 128, 2), save(6, VCC)]
        copy = 0xbeea047e
        mul = 0x100000f4  # v0 *= 2
        end = [restore(6), restore(24), pixel.FULL, 0]

        def arm(*words):
            return [*begin, 0xbf880000 | len(words), *words, *end]

        # The local VCC copy replaces the comparison, but its frozen
        # condition still controls the write after the local restore.
        stage = self.probe(arm(copy, wqm, mul, 0x7e005500, restore(VCC), 0x7e000281))
        body = re.search(r'    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),',
                         stage, re.S)
        self.assertIsNotNone(body)
        source = """#include <bit>
using uint = unsigned;
using ushort = unsigned short;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
constexpr uint run(uint mask, uint lane) {
    struct { float x; } position{float((mask >> lane) & 1u)};
    auto quad_shuffle = [&](uint bit, ushort src) {
        if (bit != ((mask >> lane) & 1u)) throw 1;
        return (mask >> src) & 1u;
    };
""" + body[1] + 'return ' + body[2] + ';}\n'
        source += """
static_assert([] {
    for (uint mask = 0; mask < 16; ++mask)
        for (uint lane = 0; lane < 4; ++lane) {
            uint expected = (mask & (1u << lane)) ? 1u : as_type<uint>(mask ? 0.5f : 1.0f);
            if (run(mask, lane) != expected) return false;
        }
    return true;
}());
"""
        subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                       input=source, text=True, check=True)

        # CMPX consumes its own copy. P1 and P2 must finish together
        # before the distinct inner, comparison and outer restores.
        cmpx = [0xbefc0308, 0xbe98047e, wqm, 0x7e0802f2, 0xbe8a047e, compare(0x14, 128, 2)]
        interp = [copy, wqm, 0xc8100000, 0xc8110001, restore(VCC)]
        tail = [restore(10), restore(24), pixel.FULL, 0x04040404]
        stage = self.probe([*cmpx, 0xbf880005, *interp, *tail])
        self.assertIn('quad_shuffle(uint(p20)', stage)
        self.assertIn('quad44 ? as_type<uint>(in.attr0.x) : r12', stage)
        self.probe([*cmpx, 0xbf880004, *interp[:3], restore(VCC), *tail], reject='SMovB64')
        sample = [0xf0800108, 0x00400004]
        self.probe([*cmpx, 0xbf880007, *interp, *sample, *tail], reject='ImageSample')
        for words, reason in (
            ([wqm, mul], 'SWqmB64'),
            ([copy, wqm, mul], 'SMovB64'),
            ([copy, wqm, mul, restore(6)], 'SMovB64'),
            ([copy, wqm, 0xbeeb0380, restore(VCC)], 'SMovB32'),
            ([copy, wqm, 0xbf820001, mul, restore(VCC)], 'SBranch'),
            ([copy, wqm, *sample, restore(VCC)], 'ImageSample'),
            ([copy, wqm, mul, restore(VCC), *sample], 'ImageSample'),
            ([copy, wqm, mul, restore(VCC), *select(VCC)], 'VCndmaskB32'),
            ([mul, copy, wqm, mul, restore(VCC)], 'SWqmB64'),
            ([save(8, 126), 0xbf880004, copy, wqm, mul, restore(VCC), restore(8)], 'SWqmB64'),
        ):
            with self.subTest(words=words):
                self.probe(arm(*words), reject=reason)
        self.probe([ZERO, *arm(copy, wqm, mul, restore(VCC))], reject='SWqmB64')

    def test_direct_exec_filter(self):
        begin = [0xbe88047e, 0xbefe0a7e, ZERO, 0x7e020283]  # v0=0, v1=3
        copy, test = 0xbe8a047e, compare(0xc5, 128, 2)  # VCC = position.x != 0
        direct, complement = sop2(21, 126, 126, VCC), sop2(21, 126, 10, 126)
        end = [restore(10), restore(8), pixel.FULL, 0]
        one, two = 0x7e000281, 0x7e000282
        # With the scalar bypass, the suffix copies v1 even on lanes
        # which would have been excluded by the skipped filter.
        cases = [
            ([copy, test, direct, 0xbf880001, one], lambda x, flag: int(not x)),
            ([test, save(10, VCC), one, complement, two], lambda x, flag: 1 if x else 2),
            ([copy, compare(3, 242, 2), scalar_compare(7, 0, 128), 0xbf840004, one,
              direct, 0xbf880002, 0x7e020282, 0x7e000301],
             lambda x, flag: 3 if not flag else 1 if x else 2),
        ]
        source = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
struct Position { float x; };
"""
        for words, expected in cases:
            stage = self.probe([*begin, *words, *end])
            if 'rdna_compare' in stage and 'rdna_compare' not in source:
                helper = re.search(r'inline uint rdna_order.*?\n}\ninline bool rdna_compare.*?\n}', stage, re.S)
                source += helper[0].replace('inline', 'constexpr') + '\n'
            body = re.search(r'    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),',
                             stage, re.S)
            self.assertIsNotNone(body)
            for x in (0, 1):
                for flag in (0, 1):
                    source += (f'static_assert([] {{ Position position{{{x}}}; uint user_data[] = {{{flag}}};\n'
                               f'{body[1]}return {body[2]} == {expected(x, flag)}u; }}());\n')
        subprocess.run(['clang++', '-std=c++23', '-x', 'c++', '-fsyntax-only', '-'],
                       input=source, text=True, check=True)

        arm = [direct, 0xbf880001, one]
        for words, reason in (
            ([copy, *arm], 'SAndn2B64'),
            ([test, *arm], 'SAndn2B64'),
            ([copy, test, 0xbeea0380, *arm], 'SAndn2B64'),
            ([copy, test, 0xbeeb0380, *arm], 'SAndn2B64'),
            ([copy, test, 0xbe8b0380, *arm], 'SMovB32'),
            ([copy, test, direct, one], 'SAndn2B64'),
            ([copy, test, direct, 0xbf880002, one], 'SAndn2B64'),
            ([copy, test, direct, 0xbf880001, 0xbe860380], 'SMovB32'),
            ([copy, test, direct, 0xbf880002, 0xf4080000, 0xfa000020], 'unproven pixel scalar read'),
            ([copy, test, direct, 0xbf880001, 0xbf840000], 'SCbranchScc0'),
            ([copy, test, direct, 0xbf880001, 0xbf860000], 'SCbranchVccz'),
        ):
            with self.subTest(words=words):
                self.probe([*begin, *words, *end], reject=reason)
        # The bypass enters the suffix before the local restore. It cannot
        # establish wave activity for a read on the filtered path.
        self.probe([*begin, copy, test, scalar_compare(7, 0, 128), 0xbf840005,
                    direct, 0xbf880004, one, 0xf4080000, 0xfa000020, two, *end],
                   reject='unproven pixel scalar read')
        self.probe([*begin, copy, test, *arm, *end[1:]], reject='SAndn2B64')
        self.probe([*begin, copy, test, *arm, restore(10), pixel.FULL, 0], reject='Exp')
        self.probe([*begin, copy, test, *arm, restore(10), 0xbf840001, one,
                    *end[1:]], reject='SCbranchScc0')

    def test_invalid_exec_copies(self):
        copy = 0xbe8a047e
        begin = [ZERO, 0xbe88047e, 0xbefe0a7e]
        for words, op in (
            ([copy, 0xbe8a0380, restore(10)], 'SMovB32'),
            ([copy, 0xbe8b0380, restore(10)], 'SMovB32'),
            ([copy, copy], 'SMovB64'),
            ([0xbe88047e], 'SMovB64'),
            ([copy, 0xbf850001, restore(10)], 'SMovB64'),
            ([0xbf840001, copy, restore(10)], 'SMovB64'),
            ([save(6, 126), copy, sop2(21, 126, 6, 126), restore(10), restore(6)], 'SAndn2B64'),
            ([copy, 0xbeea047e, restore(10), restore(VCC)], 'SMovB64'),
            ([copy, restore(10), restore(10)], 'SMovB64'),
            ([copy], 'SMovB64'),
            ([copy, *select(10), restore(10)], 'VCndmaskB32'),
            ([copy, restore(10), *select(10)], 'VCndmaskB32'),
            ([copy, save(6, 126), restore(10), restore(6)], 'SMovB64'),
            ([save(6, 126), copy, restore(6), restore(10)], 'SMovB64'),
            ([save(6, 126), copy, 0xbefe0a7e, restore(10), restore(6)], 'SWqmB64'),
            ([compare(0xc5, 128, 2), save(6, VCC), 0xbf880001, copy,
              restore(6), restore(10)], 'SMovB64'),
        ):
            with self.subTest(words=words):
                result = self.probe([*begin, *words, restore(8), pixel.FULL, 0], reject=op)
                self.assertRegex(result, rf'\tdirect_msl\tfailed\t[0-9]+\t{op}\t')

    def test_separated_exec(self):
        start = [0xbe84047e, *write(3, 5)]
        rest = [*write(2, 4), 0xf4280100, 0xfa000010, 0xbf8cc07f,
                *read(3, 11), ZERO, *read(2, 10), 0xbefe040a, pixel.FULL, 0]
        self.probe([*start, 0x92068c8c, 0xbefe0a7e, *rest])
        self.probe([0xbe84047e, 0xbefe0a7e, *write(3, 5), 0x92068c8c, *rest])
        for bad in ([*scalar(5, 0)], [*write(3, 4)], [0xbf820001, ZERO],
                    [*read(3, 11)], [*vector(8, 0)]):
            self.probe([*start, *bad, 0xbefe0a7e, *rest], reject="unsupported pixel")

    def test_modifiers(self):
        self.probe([ZERO, 0x7e0002f9, 0x00560600, pixel.FULL, 0], reject="at byte 4")
        self.probe([ZERO, 0x340000f9, 0x06160600, pixel.FULL, 0], reject="at byte 4")


if __name__ == "__main__":
    unittest.main()
