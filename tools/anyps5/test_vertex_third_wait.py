"""CPU-only third and fourth VCCZ wait controls. Set PS5_TEST_SHADER_PROBE and PS5_TEST_CXX."""
import re
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import VM_WAIT, mov
from test_vertex_vcc_direct import nested


LOAD = [0xe00c2000, 0x80020005]  # one VM serial, v[0:3]
VOTE = 0x87ea047e  # VCC = EXEC & s[4:5]
USE = 0x7e0a0300  # v5 = v0


def chain(active=(VM_WAIT, USE+2), bypass=(0x7e0a0283,), vote=(VOTE,),
          second=(VM_WAIT, USE+1), outer=(VM_WAIT,), load=LOAD):
    alternate = [*vote, 0xbf860001 + len(active), *active,
                 0xbf820000 + len(bypass), *bypass]
    return [*load, *nested(second, alternate, outer)]


def fourth(active=(VM_WAIT, USE+3), vote=(VOTE+0x200,), skip=0, third=(VM_WAIT, USE+2), **kwargs):
    # The final EXEC & s[6:7] uses the comparison of payload[3]. VCCZ
    # skips this entire arm, including its wait, directly to the join.
    return chain(third, bypass=[*vote, 0xbf860000 + len(active) + skip, *active], **kwargs)


class ThirdWait(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

    def test_join(self):
        self.check_join(chain, '3', 8)

    def test_fourth_join(self):
        # When all four votes are false, preserve the incoming v5 (id).
        self.check_join(fourth, 'votes & 8 ? 13 : id', 16)

    def check_join(self, build, fallback, cases):
        # A prior x3 and VM_CNT(1) leave just the x4 at every split.
        stage = self.lower(build(load=[0xe0082000, 0x80020905, *LOAD, VM_WAIT+1]) +
                           [VM_WAIT, 0x7e100303])
        helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
        body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        self.compile_join('using uint = unsigned;\n' + helper[0].replace('inline ', 'constexpr ') + """
constexpr bool run(uint votes) {
    struct uint2 { uint x, y; };
    uint2 shapes[]{{4, 3}};
    uint b16[20]{}, data0[]{0,0,0,0,0,0,0,0,10,11,12,13}, id = 2, inst = 42;
    b16[16] = votes & 1;
    b16[9] = votes & 2;
    b16[10] = votes & 4;
    b16[11] = votes & 8;
""" + body[1] + f"""
    uint expected = votes & 1 ? 1 : votes & 2 ? 11 : votes & 4 ? 12 : {fallback};
    return {body[2]} == expected && {body[3]} == 13;
}}
""" + ''.join(f'static_assert(run({n}));\n' for n in range(cases)))

    def test_fourth_pending_targets(self):
        for n in range(4):
            use = USE+n
            self.lower(fourth([VM_WAIT, use]) + [VM_WAIT, use])
            self.lower(fourth([use]), 'VMovB32')
            self.lower(fourth([use, VM_WAIT]), 'VMovB32')
            # Three drained edges and a fourth fallthrough still leave the
            # all-taken edge outstanding until the common wait.
            self.lower(fourth() + [use], 'VMovB32')
            self.lower(fourth() + [VM_WAIT+1, use], 'VMovB32')
            self.lower(fourth() + [0x7e000281 + (n << 17)], 'VMovB32')

    def test_fourth_wait_identity(self):
        for wait in (VM_WAIT+1, VM_WAIT | 0x4000, VM_WAIT ^ 0x100, VM_WAIT ^ 0x10):
            self.lower(fourth([wait, USE]), 'SWaitcnt')
        # The third fallthrough must independently drain the same issue.
        self.lower(fourth(third=[0x7e0a0281]), 'SWaitcnt')
        self.lower(fourth(third=[VM_WAIT+1]), 'SWaitcnt')
        self.lower(fourth([0x7e0a0281, VM_WAIT]), 'SWaitcnt')

    def test_fourth_vote_identity(self):
        self.lower(fourth(vote=[0x7c080a80]), 'VCmpGtF32')  # lane-varying
        self.lower(fourth(vote=[]), 'SWaitcnt')
        self.lower(fourth(vote=[VOTE]), 'SAndB64')
        self.lower(fourth(vote=[VOTE+0x200, 0x7e0a0281]), 'SWaitcnt')
        for half in (6, 7, 106, 107):
            self.lower(fourth(vote=[VOTE+0x200, mov(half, 128)]), 'SMovB32')
            self.lower(fourth() + [VM_WAIT, 0x7e0a0200 | half], 'VMovB32')
        # A fifth branch cannot re-use the last vote to justify a wait.
        extra = fourth([VM_WAIT, 0xbf860001, VM_WAIT])
        result = self.lower(extra, 'SWaitcnt')
        pc = 4 * (len(vertex.program(extra)) - 4)  # before POS0 and END
        self.assertIn(f'\tdirect_msl\tfailed\t{pc}\tSWaitcnt\t', result)
        wrong = fourth()
        wrong[wrong.index(0x86868607)] -= 1
        self.lower(wrong, 'VCmpGtF32')
        for delta in (-1, 1):
            self.lower(fourth(skip=delta) + [VM_WAIT], 'SCbranchVccz')

    def test_pending_targets(self):
        for n in range(4):
            use = USE+n
            self.lower(chain([VM_WAIT, use]) + [VM_WAIT, use])
            self.lower(chain([use, VM_WAIT]), 'VMovB32')
            self.lower(chain(bypass=[use]), 'VMovB32')
            self.lower(chain() + [use], 'VMovB32')
            self.lower(chain() + [VM_WAIT+1, use], 'VMovB32')
            self.lower(chain(bypass=[0x7e000281 + (n << 17)]), 'VMovB32')

    def test_queue_and_counters(self):
        for wait in (VM_WAIT+1, VM_WAIT | 0x4000, VM_WAIT ^ 0x100, VM_WAIT ^ 0x10):
            self.lower(chain([wait, USE]), 'SWaitcnt')
        self.lower(chain(outer=[]), 'SWaitcnt')
        self.lower(chain(second=[0x7e0a0281]), 'SWaitcnt')
        self.lower(chain(load=[0xe0002000, 0x80020005], second=[VM_WAIT, USE]), 'SWaitcnt')
        self.lower(chain(load=[]), 'SWaitcnt')
        self.lower(chain(load=[0xe0082000, 0x80020905, *LOAD]), 'SWaitcnt')

    def test_vote_and_join_identity(self):
        self.lower(chain(vote=[]), 'SWaitcnt')
        self.lower(chain(vote=[VOTE+0x200]), 'SAndB64')
        for half in (106, 107):
            self.lower(chain(vote=[VOTE, mov(half, 128)]), 'SMovB32')
        self.lower(chain(vote=[VOTE, 0x7e0a0281]), 'SWaitcnt')
        wrong = chain()
        wrong[wrong.index(0x86868406)] -= 1
        self.lower(wrong, 'VCmpGtF32')
        wrong = chain()
        wrong[-2] += 1  # third jump misses the common join
        self.lower(wrong + [VM_WAIT], 'SCbranchVccz')


if __name__ == '__main__':
    unittest.main()
