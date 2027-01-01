"""Generated CPU controls for the SCC0 direct-buffer VCC pair."""
import re
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import LOAD_WAIT, VM_WAIT, mov


# Direct s[24:27] + 96 binds bytes [0,112). s6 is a separate retired DWORD.
COVER = [0xf428100c, 0xfa000060]
COUNT = [0xf4200186, 0xfa000000]
CMP = 0xbf088006
CONVERT = 0x7e000c06
PAIR = [0xf4241a8c, 0xfa000050]
USE = [0x7e0a026a, 0x7e10026b]
# 0 > v5, 0 > v8, 0 > v0 into three explicit predicate pairs.
MASKS = [0x7c080af9, 0x06868080, 0x7c0810f9, 0x06868280, 0x7c0800f9, 0x06868480]


def arm(cover=COVER, count=COUNT, before=(), cmp=CMP, gap=(), branch=0xbf840000,
        convert=CONVERT, pair=PAIR, pending=(), wait=(LOAD_WAIT,), use=USE):
    active = [convert, *pair, *pending, *wait, *use]
    return [*cover, *count, LOAD_WAIT, *before, cmp, *gap, branch + len(active), *active]


PRIOR_XY = [0xe0042000, 0x80020905, VM_WAIT]  # s[8:11], v5 -> v[9:10]
XY = [0xe0042000, 0x80020000]  # v0 indexes its own replacement
XY_USE = [0x7e0a0300, 0x7e100301]


def xy_arm(before=PRIOR_XY, xy=XY, drain=(VM_WAIT,), consume=XY_USE, **kwargs):
    return arm(before=before, use=[0x7e000308, *xy, *drain, *consume], **kwargs)


class SccPair(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

    def test_selected_words(self):
        stage = self.lower(arm())
        self.assertEqual(stage.count('[[buffer('), 2)
        self.assertEqual(re.findall(r'\? b16\[(\d+)\]', stage), ['20', '21'])
        body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        # No dereference on SCC0, even though a covering slot is mandatory.
        self.compile_join("""
using uint = unsigned;
template<class T> constexpr T as_type(float x) { return __builtin_bit_cast(T, x); }
constexpr bool run(uint count, uint lo, uint hi) {
    uint id = 7, inst = 9, b4[]{count}, data[22]{};
    data[20] = 51;
    data[21] = 53;
    auto b16 = count ? data : nullptr;
""" + body[1] + f"return {body[2]} == lo && {body[3]} == hi;\n}}\n" + """
static_assert(run(0, 7, 9));
static_assert(run(1, 51, 53));
static_assert(run(0x80000000u, 51, 53));
""")

    def test_coverage(self):
        self.lower(arm(cover=[0xf420100c, 0xfa000054]))  # ends exactly at 88
        for cover in ([], [0xf420100c, 0xfa000050], [COVER[0]+2, COVER[1]]):
            self.lower(arm(cover=cover), 'SBufferLoadDwordx2')
        for reg in range(24, 28):
            self.lower(arm(before=[mov(reg, 128)]), 'SBufferLoadDwordx2')
        for pair in ([PAIR[0]+2, PAIR[1]], [PAIR[0], PAIR[1]+2],
                     [PAIR[0], 0x08000050], [PAIR[0], 0xfa00006c]):
            self.lower(arm(pair=pair), 'SBufferLoadDwordx2')

    def test_writer(self):
        # Independent vector work preserves the scalar compare.
        self.lower(arm(gap=[0xe00c2000, 0x80020905, VM_WAIT, 0x10020b08, 0x7e024301]))
        for change in (dict(cmp=0xbf068006), dict(gap=[0xbf068080]),
                       dict(before=[mov(6,129)]), dict(branch=0xbf850000),
                       dict(before=[mov(5,129)], convert=0x7e000c05), dict(count=[COUNT[0], COUNT[1]+4])):
            self.lower(arm(**change), 'SBufferLoadDwordx2')

    def test_xy_join(self):
        stage = self.lower(xy_arm(pending=MASKS))
        self.assertEqual(stage.count('const device uint* data'), 1)
        # The generated comparisons above exercise mask separation. Use a
        # plain arm to evaluate the exact emitted address and join on CPU.
        stage = self.lower(xy_arm())
        body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        self.compile_join("""
using uint = unsigned;
template<class T> constexpr T as_type(float x) { return __builtin_bit_cast(T, x); }
constexpr bool run(uint count, uint inst, uint x, uint y, uint reads) {
    struct uint2 { uint x, y; };
    uint2 shapes[]{{5, 3}};
    struct Data {
        uint accesses = 0;
        constexpr uint operator[](uint index) { ++accesses; return 100 + index; }
    } data0;
    uint id = 1, b4[]{count}, b16[22]{};
""" + body[1] + f"""
    return {body[2]} == x && {body[3]} == y && data0.accesses == reads;
}}
static_assert(run(0, 2, 1, 2, 2));
static_assert(run(1, 2, 110, 111, 4));
static_assert(run(1, 3, 0, 0, 2));
static_assert(run(0x80000000u, 0, 100, 101, 4));
""")

    def test_xy_ownership(self):
        # Even an identical slot created under a previous guard is insufficient.
        conditional = self.lower(xy_arm(before=[CMP, 0xbf840003, *PRIOR_XY]), 'BufferLoadFormatXy')
        self.assertIn('SCC XY requires unconditional formatted view', conditional)
        for prior in ([], [0xe0042000, 0x80030905, VM_WAIT],  # different root
                      [0xe0002000, 0x80020905, VM_WAIT],      # only X
                      [0xe0042004, 0x80020905, VM_WAIT],      # shifted
                      [0xe0342000, 0x80020905, VM_WAIT]):     # raw x2
            self.lower(xy_arm(before=prior), 'BufferLoadFormatXy')
        for reg in range(8, 12):
            self.lower(xy_arm(before=PRIOR_XY + [mov(reg, 128)]), 'BufferLoadFormatXy')
        for xy in ([XY[0]+4, XY[1]], [XY[0], 0x06020000], [XY[0], 0x80030000]):
            self.lower(xy_arm(xy=xy), 'BufferLoadFormatXy')

    def test_xy_retirement(self):
        for wait in (VM_WAIT+1, VM_WAIT | 0x4000, LOAD_WAIT):
            self.lower(xy_arm(drain=[wait]), 'SWaitcnt')
        for use in XY_USE:
            self.lower(xy_arm(drain=[use, VM_WAIT]), 'VMovB32')
            self.lower(xy_arm() + [use], 'VMovB32')  # no incoming v0/v1
        self.lower(xy_arm(drain=[], consume=[]), 'Exp')
        self.lower(xy_arm(consume=XY + [VM_WAIT]), 'BufferLoadFormatXy')
        self.lower(arm(before=PRIOR_XY, pending=XY), 'BufferLoadFormatXy')

    def test_pair_lifetime(self):
        self.lower(arm(pending=MASKS))
        self.lower(arm(pending=MASKS, use=[0x1002d6f9, 0x8686066a]))
        for word in USE:
            self.lower(arm(before=[mov(106,129), mov(107,130)], pending=[word]), 'VMovB32')
            self.lower(arm() + [word], 'VMovB32')
        for wait in (LOAD_WAIT | 0x100, VM_WAIT):
            self.lower(arm(wait=[wait]), 'SWaitcnt')
        self.lower(arm(wait=[], use=[0x7e0a0281]), 'Exp')
        for half in (106, 107):
            self.lower(arm(pending=[mov(half,128)]), 'SMovB32')
        self.lower(arm(use=[0xbf860001, USE[0]]), 'SCbranchVccz')
        # Conditional VMEM needs its own proof even after the scalar drain.
        self.lower(arm(use=[*USE, 0xe0042000, 0x80020005, VM_WAIT]), 'BufferLoadFormatXy')
        self.lower(arm(pending=[0x7c080a80]), 'VCmpGtF32')
        self.lower(arm(pending=MASKS[2:]), 'VCmpGtF32')
        self.lower(arm(pending=MASKS) + [0xbf860001, USE[0]], 'SCbranchVccz')
        for reg in range(6):
            self.lower(arm(pending=MASKS) + [0x7e0a0200 | reg], 'VMovB32')


if __name__ == '__main__':
    unittest.main()
