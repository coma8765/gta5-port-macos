"""Generated SCC0 x16 controls. Set PS5_TEST_SHADER_PROBE to the offline probe."""
import re
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import LOAD_WAIT, mov


# The last mandatory word establishes [0,80). The private load [16,80)
# overwrites s40, which supplied the comparison in the first variant.
PREFIX = [0xf4200f0c, 0xfa00004c]
WIDE = [0xf4300a0c, 0xfa000010]
USE = [0x7e0a0228, 0x7e100237]
BODY = WIDE + [LOAD_WAIT] + USE


def guarded(body=BODY, prefix=PREFIX, reg=40, gap=(), before=(), branch=0xbf840000):
    control = [0xf420000e | reg << 6, 0xfa000004]
    return [*control, *prefix, LOAD_WAIT, *before, 0xbf088000 | reg, *gap,
            branch | len(body), *body]


class SccWide(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

    def test_unsigned_selection(self):
        for reg in (40, 106):
            stage = self.lower(guarded(reg=reg))
            self.assertEqual(stage.count('[[buffer('), 2)
            self.assertEqual(re.findall(r'\? b16\[(\d+)\]', stage), list(map(str, range(4, 20))))
            join = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                             r'as_type<float>\((\w+)\)', stage, re.S)
            # A null pointer on bypass detects a speculative access. Reuse
            # the same translated body with both outcomes and the sign bit.
            self.compile_join("""
using uint = unsigned;
constexpr bool run(uint control, uint x, uint y) {
    uint id = 5, inst = 8, b20[]{42, control}, data[20]{};
    data[4] = 71;
    data[19] = 93;
    auto b16 = control ? data : nullptr;
""" + join[1] + f"""
    return {join[2]} == x && {join[3]} == y;
}}
static_assert(run(0,5,8) && run(1,71,93) && run(0x80000000u,71,93));
""")
        # Independent vector work preserves the reaching comparison.
        self.lower(guarded(gap=[0x10040b08, 0x3e040b08]))

    def test_four_columns(self):
        # Four independent columns. Each consumes all four rows after
        # LGKM(0), including the private replacement of the test word.
        for fused in (False, True):
            body = WIDE + [LOAD_WAIT]
            for j in range(4):
                dst = 10+j
                body += [0xd5410000 | dst, (48+j) | (261 << 9) | ((52+j) << 18)]
                if fused:
                    body += [0xd5410000 | dst, (44+j) | (264 << 9) | ((256+dst) << 18)]
                else:
                    body += [0x3e000000 | (dst << 17) | (8 << 9) | (44+j)]
                body += [0x3e000000 | (dst << 17) | (5 << 9) | (40+j)]
            stage = self.lower(guarded(body))
            for j in range(16):
                self.assertIn(f'as_type<float>(r{j})', stage)

    def test_provenance(self):
        for prefix in ([], [PREFIX[0], PREFIX[1]-4], [PREFIX[0]+2, PREFIX[1]]):
            failure = self.lower(guarded(prefix=prefix), 'SBufferLoadDwordx16')
            self.assertIn('covering unconditional buffer prefix', failure)
        for reg in range(24, 28):
            self.lower(guarded(before=[mov(reg, 128)]), 'SBufferLoadDwordx16')
        for gap in ([0xbf068080], [mov(40, 128)], [0x87048080]):
            self.lower(guarded(gap=gap), 'SBufferLoadDwordx16')
        self.lower(guarded(branch=0xbf850000), 'SBufferLoadDwordx16')
        self.lower(guarded([0xf430050c, WIDE[1], LOAD_WAIT, *USE]), 'SBufferLoadDwordx16')
        self.lower(guarded([WIDE[0], WIDE[1]+2, LOAD_WAIT, *USE]), 'SBufferLoadDwordx16')

    def test_wait_and_join(self):
        self.lower(guarded(WIDE + USE + [LOAD_WAIT]), 'VMovB32')
        self.lower(guarded(WIDE + [LOAD_WAIT | 0x100] + USE), 'SWaitcnt')
        self.lower(guarded(BODY + [0xbf820001]) + [0x7e0a0281], 'SBranch')
        self.lower(guarded(BODY + [mov(40, 129)]), 'SMovB32')
        for reg in range(40, 56):
            self.lower(guarded() + [0x7e0a0200 | reg], 'VMovB32')


if __name__ == '__main__':
    unittest.main()
