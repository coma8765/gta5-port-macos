"""Generated primitive V_CMP_NLT_F32 tests. Set PS5_TEST_SHADER_PROBE to shader_probe."""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_shader_1660 import LOAD_WAIT, mov, program


NLT = [0x7c1d00f9, 0x86060005]  # VCC = !(v5 < +0)
SELECT = [0xd5010005, 264 | 261 << 9 | 106 << 18]
SAVE, RESTORE = 0xbe96246a, 0xbefe0416
VM_WAIT = 0xbf8c3f70


def paired():
    # Generate two VCCZ arms. Each converts v6 to an index in v5, loads
    # into v5, then conditionally replaces the result under EXEC.
    def arm(d, offset, replacement):
        base = d // 2
        return [
            0x7e0c02f2, 0xf4080004 | d << 6, 0xfa000020,
            0xf4080004 | (d+4) << 6, 0xfa000030, LOAD_WAIT,
            0xf4280000 | (d+8) << 6 | base, 0xfa000000,
            0xf4241a80 | base, 0xfa000040, 0xf42c0000 | base, 0xfa000000 | offset, LOAD_WAIT,
            0x7e0a0f06, 0xe0002000, 0x80000505 | (d+4)//4 << 16, VM_WAIT,
            *NLT, SAVE, 0xbf880001, replacement, RESTORE,
        ]

    left, right = arm(12, 160, 0x7e0a0308), arm(24, 96, 0x7e0a0281)
    return [
        0xf4080a04, 0xfa000000, LOAD_WAIT, 0xf4200b14, 0xfa000010, LOAD_WAIT,
        0x7c1a58f9, 0x8686b080, 0xbeea0430, 0xbf860001 + len(left),
        *left, 0xbf820000 + len(right), *right,
    ]


class VertexNlt(unittest.TestCase):
    def lower(self, body, reject=None):
        words = program(body)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'primitive-generated.bin'
            path.write_bytes(struct.pack(f'<{len(words)}I', *words))
            stage = subprocess.check_output([os.environ['PS5_TEST_SHADER_PROBE'], '--no-metal',
                                             '--vertex-inspect', '-', path], text=True)
        self.assertIn('\tdecode\tok\t', stage)
        if reject:
            self.assertRegex(stage, rf'\tdirect_msl\tfailed\t\d+\t{reject}\t')
            return
        for step in ('ir32', 'ir64', 'direct_msl'):
            self.assertIn(f'\t{step}\tok\t', stage)
        self.assertIn('\tmetal\tskipped', stage)
        return stage

    def test_guarded_join(self):
        stage = self.lower(paired())
        # Check the reads themselves are conditional, then evaluate the emitted
        # helper, both EXEC selections and the outer join as constant expressions.
        for guard in ('(rdna_compare(0u, b1[0], 13u))', '(!(rdna_compare(0u, b1[0], 13u)))'):
            self.assertIn(guard + ' && ', stage)
        self.assertEqual(stage.count(', 0u, 14u)'), 2)
        helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
        body = re.search(r'    const uint2 shape0.*?return float4\(as_type<float>\((\w+)\)', stage, re.S)
        code = """#include <bit>
using uint = unsigned;
struct uint2 { uint x, y; };
template<class T> constexpr T as_type(uint x) { return std::bit_cast<T>(x); }
""" + helper[0].replace('inline ', 'constexpr ') + """
constexpr uint run(uint gate, uint value) {
    uint b1[]{gate}, data0[]{0, value}, inst = 42;
    uint2 shapes[]{{1, 2}};
""" + body[0].split('return float4')[0] + 'return ' + body[1] + ';}\n'
        for gate, replacement in [(0, 1), (0x80000000, 1), (0x3f800000, 42)]:
            for bits in (0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000,
                         0x7fc00001, 0xff800001, 1, 0x80000001):
                value, = struct.unpack('<f', struct.pack('<I', bits))
                expected = bits if value < 0 else replacement
                code += f'static_assert(run({gate}u, {bits}u) == {expected}u);\n'
        subprocess.run([os.environ.get('PS5_TEST_CXX', 'c++'), '-std=c++20', '-x', 'c++', '-fsyntax-only', '-'],
                       input=code, text=True, check=True)

    def test_encoding_and_retirement(self):
        load = [0xe0002000, 0x80020505]
        self.lower(load + [VM_WAIT] + NLT + SELECT)
        for wait in ([], [VM_WAIT + 1]):
            self.lower(load + wait + NLT + [VM_WAIT] + SELECT, 'VCmpNltF32')
        for bit in range(8, 32):
            if bit in (16, 24):  # Selector 7 is rejected by the decoder itself.
                continue
            self.lower([NLT[0], NLT[1] ^ (1 << bit)] + SELECT, 'VCmpNltF32')
        for bad in ([0x7c1c0b05], [NLT[0] + 512, NLT[1]], [NLT[0], 0x8606003f]):
            self.lower(bad + SELECT, 'VCmpNltF32')

    def test_lane_lifetime(self):
        # Overwriting the VGPR cannot change an already computed predicate.
        stage = self.lower(NLT + [0x7e0a0281] + SELECT)
        self.assertIn('rdna_compare(id, 0u, 14u)', stage)
        other = self.lower([NLT[0], 0x86060008] + SELECT)
        self.assertIn('rdna_compare(inst, 0u, 14u)', other)
        # Neither half retains a scalar word, and either write kills the pair.
        for half in (106, 107):
            self.lower([mov(half, 129)] + NLT + [0x7e0a0200 | half], 'VMovB32')
            self.lower(NLT + [mov(half, 128)] + SELECT, 'VCndmaskB32')
        self.lower(paired() + SELECT, 'VCndmaskB32')
        for branch, op in [(0xbf860001, 'SCbranchVccz'), (0xbf870001, 'SCbranchVccnz')]:
            self.lower(NLT + [branch, 0x7e0a0281], op)
        # A skipped EXEC arm cannot supply a fresh register or a scalar load.
        self.lower(NLT + [SAVE, 0xbf880001, 0x7e120281, RESTORE, 0x7e0a0309], 'VMovB32')
        self.lower(NLT + [SAVE, 0xbf880003, 0xf4080a04, 0xfa000000, LOAD_WAIT, RESTORE],
                   'SLoadDwordx4')


if __name__ == '__main__':
    unittest.main()
