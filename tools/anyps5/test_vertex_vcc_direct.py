"""CPU controls for the direct x4 VCCZ alternate. Set PS5_TEST_SHADER_PROBE and PS5_TEST_CXX."""
import re
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import LOAD_WAIT, mov


# The comparison sees the first retired word from s[24:27]+64.
PRIOR = [0xf4280c0c, 0xfa000040, LOAD_WAIT]
GT = [0x7c0900f9, 0x86860030]
QUAD = [0xf428010c, 0xfa000020, LOAD_WAIT]  # s[4:7], same descriptor +32
USE = [0x7e0a0204, 0x7e100207]


def branch(target, skip=0, vote=0xbf860003):
    # Positive: set v5/v8 to 1/2 and jump over the entire alternate.
    return [vote, 0x7e0a0281, 0x7e100282, 0xbf820000 | (len(target)+skip), *target]


class DirectVcc(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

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
        votes = [GT[0], 0x86860005, GT[0], 0x86868406, GT[0], 0x86868607]
        arm = branch(QUAD + votes + [0xbf860001, 0x7e0a0283])
        self.lower(PRIOR + GT + arm)
        for reg in (4, 5, 6, 7, 106, 107):
            self.lower(PRIOR + GT + arm + [0x7e0a0200 | reg], 'VMovB32')
        # The direct path wrote no temporary descriptor in s[0:3].
        self.lower([mov(0, 129)] + PRIOR + GT + arm + [0x7e0a0200])
        for reg in range(4, 8):
            self.lower(PRIOR + GT + branch(QUAD + USE) + [0x7e0a0200 | reg], 'VMovB32')
        self.lower(PRIOR + GT + branch(QUAD + votes[:3] + [0x86868405]), 'VCmpGtF32')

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
