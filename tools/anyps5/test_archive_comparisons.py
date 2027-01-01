"""CPU-only generated comparison tests. Set PS5_TEST_SHADER_PROBE to shader_probe."""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_shader_1660 import mov, program
from test_shader_1662 import compare, restore, save, sdwa
from test_shader_1666 import ZERO, scalar, vector
import test_shader_1667 as pixel


class Comparisons(unittest.TestCase):
    def setUp(self):
        self.code = """#include <bit>
#include <initializer_list>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
"""

    def compile_checks(self):
        subprocess.run(["c++", "-std=c++23", "-x", "c++", "-fsyntax-only", "-"],
                       input=self.code, text=True, check=True)

    def vertex(self, body, reject=None):
        words = program(body)
        with tempfile.TemporaryDirectory() as directory:
            shader = Path(directory) / "primitive-generated.bin"
            shader.write_bytes(struct.pack(f"<{len(words)}I", *words))
            stage = subprocess.check_output([os.environ["PS5_TEST_SHADER_PROBE"], "--no-metal",
                                             "--vertex-inspect", "-", shader], text=True)
        self.assertIn("\tdecode\tok\t", stage)
        if reject:
            self.assertRegex(stage, rf"\tdirect_msl\tfailed\t\d+\t{reject}\t")
            return
        for step in ("ir32", "ir64", "direct_msl"):
            self.assertIn(f"\t{step}\tok\t", stage)
        self.assertIn("\tmetal\tskipped", stage)
        result = re.search(r"instance_id\]\]\) \{(.*?)return float4\(as_type<float>\((\w+)\), "
                           r"as_type<float>\((\w+)\)", stage, re.S)
        self.assertIsNotNone(result)
        return result.groups()

    def pixel(self, words, reject=None):
        stage = pixel.PixelTest.probe(self, [*words, pixel.FULL, 0], reject=reject)
        if reject:
            self.assertRegex(stage, rf"\tdirect_msl\tfailed\t\d+\t{reject}\t")
            return
        for step in ("ir32", "ir64"):
            self.assertIn(f"\t{step}\tok\t", stage)
        result = re.search(r"    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((\w+),",
                           stage, re.S)
        self.assertIsNotNone(result)
        if "inline uint rdna_order" in stage and "rdna_compare" not in self.code:
            helper = re.search(r"inline uint rdna_order.*?inline bool rdna_compare.*?\n}", stage, re.S)
            self.code += helper[0].replace("inline ", "constexpr ") + "\n"
        return result.groups()

    def test_pixel_exec(self):
        # v0 is both input and masked destination. An independent outer
        # predicate admits only lanes with nonzero position.x.
        begin = [0xbe98047e, 0xbefe0a7e]
        guard = [compare(0xc5, 128, 2), save(6, 106), 0xbe8a047e]
        end = [restore(10), restore(6), restore(24)]
        self.code += "struct Position { float x; };\n"
        cases = [
            ([compare(0xd6, 129, 0)], "VCmpxGeU32", lambda x, f: 1 >= x),
            ([compare(0xd1, 4, 0)], "VCmpxLtU32", lambda x, f: 2 < x),
            (sdwa(0xd1, 4, 131, 0x86860000), "VCmpxLtU32", lambda x, f: 2 < 3),
            ([compare(0xd5, 128, 0)], "VCmpxNeU32", lambda x, f: x != 0),
            ([compare(0xd2, 129, 0)], "VCmpxEqU32", lambda x, f: x == 1),
            ([compare(0x13, 128, 0)], "VCmpxLeF32", lambda x, f: 0 <= f),
            ([compare(0x1d, 128, 0)], "VCmpxNeqF32", lambda x, f: 0 != f),
            (sdwa(0x1b, 0, 128, 0x86060000), "VCmpxNgtF32", lambda x, f: not f > 0),
        ]
        for op, name, predicate in cases:
            for bits in (0, 1, 0x80000000, 0xbf800000, 0x3f800000, 0x7fc00001, 0xffffffff):
                prefix = [*begin, *scalar(4, 2), *vector(0, bits), *guard]
                body, value = self.pixel([*prefix, *op, 0xbf880001, 0x7e000287, *end])
                f = struct.unpack("<f", struct.pack("<I", bits))[0]
                live = 7 if predicate(bits, f) else bits
                self.code += f"""
static_assert([] {{
    for (uint width : {{32u, 64u}}) {{
        for (uint count : {{0u, width/2, width}}) {{
            for (uint lane = 0; lane < width; ++lane) {{
                Position position{{float(lane < count)}};
                {body}
                if ({value} != (lane < count ? {live}u : {bits}u)) return false;
            }}
        }}
    }}
    return true;
}}());
"""
            self.pixel([*prefix, *op, 0xbf880001, ZERO, restore(12), *end], name)
            self.pixel([*prefix, *op, ZERO, *end], name)
        for op, name in [(sdwa(0xd1, 4, 131, 0x86850000), "VCmpxLtU32"),
                         (sdwa(0x1b, 0, 128, 0x86060100), "VCmpxNgtF32")]:
            self.pixel([*prefix, *op, 0xbf880001, ZERO, *end], name)
        # No local snapshot, unreadable SGPR, and overwrite of either
        # protected half must fail even with a plausible branch target.
        self.pixel([*begin, ZERO, compare(0xd2, 128, 0), 0xbf880001, ZERO, restore(24)], "VCmpxEqU32")
        self.pixel([*prefix, compare(0xd1, 40, 0), 0xbf880001, ZERO, *end], "VCmpxLtU32")
        for half in (10, 11):
            self.pixel([*prefix, compare(0xd6, 129, 0), 0xbf880001, mov(half, 129), *end], "SMovB32")
        self.compile_checks()

    def test_vertex_exec(self):
        for opcode, src, name in [(0x91, 107, "VCmpxLtI32"), (0xd2, 4, "VCmpxEqU32")]:
            op = compare(opcode, src, 5)
            copy = 0xbe96047e
            arm = [op, 0xbf880001, 0x7e0a0287, restore(22)]
            for a in (-2**31, -1, 0, 2**31-1):
                body, value, _ = self.vertex([*scalar(src, a & 0xffffffff), copy, *arm])
                for b in (-2**31, -1, 0, 2**31-1):
                    active = a < b if opcode == 0x91 else a == b
                    expected = 7 if active else b & 0xffffffff
                    self.code += (f"static_assert([] {{ uint id = {b&0xffffffff}u; {body}"
                                  f"return {value} == {expected}u; }}());\n")
            self.vertex([copy, *arm], name)
            self.vertex([mov(src, 129), *arm], name)
            self.vertex([mov(src, 129), copy, *arm[:-1], restore(20)], name)
            self.vertex([mov(src, 129), copy, op, 0x7e0a0287, restore(22)], name)
            self.vertex([mov(src, 129), copy, op, 0xbf880001, mov(23, 129), restore(22)], "SMovB32")
        # CMPX leaves a scalar VCC_HI input readable after reconvergence.
        body, _, hi = self.vertex([mov(107, 193), copy, compare(0x91, 107, 5), *arm[1:], 0x7e10026b])
        self.code += f"static_assert([] {{ uint id = 0; {body}return {hi} == 0xffffffffu; }}());\n"
        self.vertex([0x7d840a82, copy, compare(0x91, 107, 5), *arm[1:]], "VCmpxLtI32")
        self.compile_checks()

    def test_scalar_inequality(self):
        for base in (40, 106):
            op = 0xbf132a00 | base
            for a, b in [(0, 0), (1, 0), (1 << 63, 0), (2**64-1, 2**64-1)]:
                for branch in (0xbf840001, 0xbf850001):
                    body, value = self.pixel([*scalar(base, a & 0xffffffff), *scalar(base+1, a >> 32),
                                              *scalar(42, b & 0xffffffff), *scalar(43, b >> 32),
                                              ZERO, op, mov(base, 128), branch, 0x7e000281])
                    expected = int((a != b) == (branch == 0xbf840001))
                    self.code += f"static_assert([] {{{body}return {value};}}() == {expected}u);\n"
            regs = [base, base+1, 42, 43]
            for missing in regs:
                self.pixel([ZERO, *(mov(r, 128) for r in regs if r != missing), op], "SCmpLgU64")
        ready, _ = self.pixel([ZERO, mov(42, 129), mov(43, 129), 0xf4040a00, 0xfa000000,
                               0xbf8cc07f, 0xbf132a28])
        self.assertIn("b0[0] != 1u || b0[1] != 1u", ready)
        # Lane VCC, stale high word after a mask, saved EXEC, odd pairs,
        # and a still-pending scalar load cannot supply a scalar pair.
        for prefix, src in [([0x7d840080], 106), ([0x7d840080, mov(106, 129)], 106),
                            ([0xbea8047e], 40), ([mov(41, 129)], 41),
                            ([0xf4040a00, 0xfa000000], 40)]:
            self.pixel([ZERO, mov(42, 129), mov(43, 129), *prefix, 0xbf132a00 | src], "SCmpLgU64")
        self.compile_checks()

    def test_signed_min(self):
        for half in (106, 107):
            op = 0x836a0004 | half << 8
            for a, b in [(-2**31, 2**31-1), (2**31-1, -2**31), (-3, -2), (-1, -1), (0, 0)]:
                for branch in (0xbf840001, 0xbf850001):
                    # Export the minimum and untouched high word, overwriting
                    # the latter export with 7 only on the fallthrough edge.
                    hi = (b if half == 107 else 9) & 0xffffffff
                    body, x, y = self.vertex([*scalar(4, a & 0xffffffff), mov(107, 137),
                                              *scalar(half, b & 0xffffffff), op, 0x7e0a026a,
                                              0x7e10026b, branch, 0x7e100287])
                    expected = 7 if (a < b) == (branch == 0xbf840001) else hi
                    self.code += (f"static_assert([] {{{body}return {x} == {min(a,b)&0xffffffff}u"
                                  f" && {y} == {expected}u; }}());\n")
            self.vertex([mov(4, 129), op], "SMinI32")
            self.vertex([mov(half, 129), op], "SMinI32")
            self.vertex([mov(4, 129), mov(half, 129), 0x7d840a82, op], "SMinI32")
        self.compile_checks()


if __name__ == "__main__":
    unittest.main()
