"""CPU checks for post-add x2 V_MAC_F32. Set PS5_TEST_SHADER_PROBE and PS5_TEST_CXX."""
import re
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import LOAD_WAIT, VM_WAIT


def mac(dst, a, b):
    return [0xd51f0000 | dst, (1 << 27) | (256 + a) | ((256 + b) << 9)]


class ScaledMac(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

    def test_join(self):
        # Positive vote skips the reload and sets v5 to 1. Otherwise
        # the selected payload supplies v5. Both enter the same MAC.
        prefix = [0xf4080a04, 0xfa000010, LOAD_WAIT, 0xf4280b14, 0xfa000020, LOAD_WAIT,
                  0x7c0900f9, 0x8686002c, 0xbf860002, 0x7e0a02f2, 0xbf820007,
                  0xf4080c04, 0xfa000010, LOAD_WAIT, 0xf4280d18, 0xfa000010, LOAD_WAIT,
                  0x7e0a0235]
        # Preserve id in v6 before the split. Consume the MAC via
        # literal * v5 + s20 and a second literal multiply in v8.
        suffix = [0xbe9403ff, 0x3f800000, 0xd5410008, 255 | (261 << 9) | (20 << 18),
                  0x40000000, 0x101010ff, 0x3f000000]
        stage = self.lower([0x7e0c0305] + prefix + mac(5, 6, 8) + suffix)
        self.assertIn('#pragma clang fp contract(off)', stage)
        self.assertNotIn('fma(', stage)
        self.assertEqual(stage.count('[[buffer('), 3)
        helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
        body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        code = """
#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
""" + helper[0].replace('inline ', 'constexpr ') + """
constexpr bool run(uint vote, float x, float y, float payload, float expected) {
    uint id = as_type<uint>(x), inst = as_type<uint>(y);
    uint b1[]{vote,0}, data[]{0,as_type<uint>(payload)};
    const uint* b2 = vote == 0x3f800000u ? b1 : data;
    {
""" + body[1] + f"""
    return {body[2]} == as_type<uint>(expected) && {body[3]} == as_type<uint>(expected + 0.5f);
    }}
}}
static_assert(run(0x3f800000u, 2, 3, 42, 14));
static_assert(run(0u, 2, 3, 42, 96));
static_assert(run(0x7fc00000u, -2, 3, 4, -4));
// A fused product would leave a nonzero residual.
static_assert(run(0x3f800000u, -0x1.000002p0f, 0x1.fffffcp-1f, 0, 0));
"""
        self.compile_join(code)
        for index in (13, 16):
            bad = prefix.copy()
            bad[index] |= 256
            self.lower(bad + mac(5, 5, 8), 'SWaitcnt')

    def test_retirement_and_aliases(self):
        # Replace v5. A pending fetch hides the incoming id even as VDST.
        load = [0xe0002000, 0x80020505]
        for args in ((5, 8, 8), (8, 5, 8), (8, 8, 5), (5, 5, 5)):
            op = mac(*args)
            for wait in ([], [VM_WAIT + 1]):
                self.lower(load + wait + op + [VM_WAIT], 'VMacF32')
            stage = self.lower(load + [VM_WAIT] + op)
            dst, a, b = ('word56_0' if v == 5 else 'inst' for v in args)
            self.assertIn(f'float p0 = as_type<float>({a}) * as_type<float>({b});', stage)
            self.assertIn(f'as_type<uint>((p0 + as_type<float>({dst})) * 2.0f)', stage)

    def test_layout(self):
        for args in ((30, 5, 8), (5, 30, 8), (5, 8, 30)):
            self.lower(mac(*args), 'VMacF32')
        word, operands = mac(5, 5, 8)
        for bit in (8, 9, 10, 15):  # op_sel is rejected by the decoder
            self.lower([word ^ (1 << bit), operands], 'VMacF32')
        for bit in range(18, 32):
            self.lower([word, operands ^ (1 << bit)], 'VMacF32')
        self.lower([0xd52b0005, operands], 'VMacF32')
        self.lower([0xbe940381, word, (operands & ~511) | 20], 'VMacF32')


if __name__ == '__main__':
    unittest.main()
