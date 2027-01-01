"""Generated CPU controls. Set PS5_TEST_SHADER_PROBE and optionally PS5_TEST_CXX."""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_shader_1660 import LOAD_WAIT, PARAM, POSITION, program, sop


LOW = sop(0x92000000, 106, 128 + 8, 128 + 23)
HIGH = sop(0x92000000, 107, 128 + 3, 128 + 2)
READ_LOW, READ_HIGH = 0x7e0a026a, 0x7e10026b
EQUAL = 0xbf066a80
EXEC_VCC = 0x85ea807e
CHOOSE = [0xd5010005, 261 | (264 << 9) | (106 << 18)]


class VccExponent(unittest.TestCase):
    def lower(self, suffix, reject=None, body=()):
        words = program(list(body), exports=POSITION + suffix + PARAM)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'primitive-generated.bin'
            path.write_bytes(struct.pack(f'<{len(words)}I', *words))
            stage = subprocess.check_output([os.environ['PS5_TEST_SHADER_PROBE'], '--no-metal',
                                             '--vertex-inspect', '-', path], text=True)
        self.assertIn('\tdecode\tok\t', stage)
        if reject:
            self.assertRegex(stage, rf'\tdirect_msl\tfailed\t\d+\t{reject}\t')
        else:
            for step in ('ir32', 'ir64', 'direct_msl'):
                self.assertIn(f'\t{step}\tok\t', stage)
            self.assertIn('\tmetal\tskipped', stage)
        return stage

    def test_consumers(self):
        # v11 = saturate(mask * abs(v5)), restore sign, truncate, export.
        mul = [0x10160af9, 0x2686266a]
        sign = [0xd54a0005, 255 | (261 << 9) | (267 << 18), 0x80000000]
        stage = self.lower([LOW] + mul + sign + [0x7e0a4305])
        mask = sum(1 << bit for bit in range(23, 31))
        self.assertIn(f'saturate(as_type<float>({mask}u) * abs(as_type<float>(id)))', stage)
        self.assertIn('float4(as_type<float>(inst), as_type<float>(r2)', stage)
        body = re.search(r'instance_id\]\]\) \{(.*?)return ArchiveVertexOut', stage, re.S)[1]
        # Run the emitted expressions with a CPU saturate model. The
        # reference uses just the input sign and zero/nonzero magnitude.
        code = """
#include <bit>
#include <cmath>
#include <initializer_list>
using uint = unsigned;
using std::abs;
using std::trunc;
template<class T> T as_type(auto x) { return std::bit_cast<T>(x); }
float saturate(float x) { return std::fmin(1.f, std::fmax(0.f, x)); }
uint run(uint id) {
""" + body + """
    return r2;
}
int main() {
    for (uint x : {0u, 0x3f000000u, 0x40400000u, 0x7f800000u})
        for (uint sign : {0u, 0x80000000u})
            if (run(x | sign) != (sign | (x ? 0x3f800000u : 0u))) return 1;
}
"""
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / 'check'
            subprocess.run([os.environ.get('PS5_TEST_CXX', 'c++'), '-std=c++20', '-x', 'c++',
                            '-', '-o', exe], input=code, text=True, check=True)
            subprocess.run([exe], check=True)
        self.lower([LOW, EQUAL, EXEC_VCC] + mul, 'VMulF32')
        self.lower([LOW, mul[0], mul[1] ^ 1], 'VMulF32')
        self.lower([LOW] + sign, 'VBfiB32')

    def test_scc_and_pair_lifetime(self):
        for value in (0, 1):
            # Compare old low, replace it, select EXEC into s4:5 using old SCC.
            pick = [0xd5010005, 261 | (264 << 9) | (4 << 18)]
            stage = self.lower([0x886aff80, value, EQUAL, LOW, 0x8584807e] + pick)
            self.assertIn(f'r0 = 0u | {value}u;', stage)
            self.assertIn('r1 = (0u == r0) ? inst : id;', stage)
        self.lower([LOW, EXEC_VCC], 'SCselectB64')
        self.lower([LOW, EQUAL, EXEC_VCC, LOW] + CHOOSE, 'VCndmaskB32')
        self.lower([LOW, EQUAL, EXEC_VCC, LOW, READ_HIGH], 'VMovB32')
        self.lower([LOW, EQUAL, EXEC_VCC, READ_LOW], 'VMovB32')
        stage = self.lower([HIGH, LOW, READ_HIGH, READ_LOW])
        self.assertIn('r0 = 28u;', stage)
        self.assertIn('r1 = 2139095040u;', stage)

    def test_pending_and_scope(self):
        for load in (0xf4201a86, 0xf4241a86):
            self.lower([load, 0xfa000000, LOW, LOAD_WAIT], 'SBfmB32')
            stage = self.lower([load, 0xfa000000, LOAD_WAIT, LOW, READ_LOW])
            self.assertIn('r0 = 2139095040u;', stage)
        high = [0xf4201ac6, 0xfa000000, LOW]
        self.lower(high + [READ_HIGH, LOAD_WAIT], 'VMovB32')
        self.assertIn('r0 = b4[0];', self.lower(high + [LOAD_WAIT, READ_HIGH]))
        for width, shift in ((7, 23), (8, 24), (40, 23), (8, 55), (0, 23)):
            self.lower([sop(0x92000000, 106, 128 + width, 128 + shift)], 'SBfmB32')
        for op in (0x926a9706, 0x926a0688, 0x927e9788):
            self.lower([op], 'SBfmB32')
        # An EXEC skip cannot publish this private scalar at reconvergence.
        self.lower([READ_LOW], 'SBfmB32', [0x7d840a83, 0xbe96246a, 0xbf880001, LOW, 0xbefe0416])


if __name__ == '__main__':
    unittest.main()
