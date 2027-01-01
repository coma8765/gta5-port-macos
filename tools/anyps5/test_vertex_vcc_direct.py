"""CPU controls for the direct x4 VCCZ alternate. Set PS5_TEST_SHADER_PROBE and PS5_TEST_CXX."""
import re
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
VOTES = [GT[0], 0x86860005, GT[0], 0x86868406, GT[0], 0x86868607]


def nested(active, alternate=(0x7e0a0283,), outer=(), gap=()):
    target = [*QUAD, *VOTES, *gap, 0xbf860001 + len(active), *active,
              0xbf820000 + len(alternate), *alternate]
    return [*PRIOR, *GT, 0xbf860003 + len(outer), *outer, 0x7e0a0281, 0x7e100282,
            0xbf820000 + len(target), *target]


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
        arm = branch(QUAD + VOTES + [0xbf860001, 0x7e0a0283])
        self.lower(PRIOR + GT + arm)
        for reg in (4, 5, 6, 7, 106, 107):
            self.lower(PRIOR + GT + arm + [0x7e0a0200 | reg], 'VMovB32')
        # The direct path wrote no temporary descriptor in s[0:3].
        self.lower([mov(0, 129)] + PRIOR + GT + arm + [0x7e0a0200])
        for reg in range(4, 8):
            self.lower(PRIOR + GT + branch(QUAD + USE) + [0x7e0a0200 | reg], 'VMovB32')
        self.lower(PRIOR + GT + branch(QUAD + VOTES[:3] + [0x86868405]), 'VCmpGtF32')

    def check_nested_join(self, stage, fallback, cases=((31, 31),), upper=False):
        helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
        body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        wide = re.search(r'inline uint vertex_extract64.*?\n}', stage, re.S)
        helpers = helper[0] + (wide[0] if wide else '')
        code = '#include <algorithm>\nusing std::min;\n' if wide else ''
        code += 'using uint = unsigned;\n'
        code += helpers.replace('inline ', 'constexpr ') + """
constexpr bool run(uint outer, uint inner, uint next, uint x, uint y, uint raw = 31, uint last = 0) {
    struct uint2 { uint x, y; };
    uint2 shapes[]{{0, 42}};
    uint b16[20]{}, b0[]{raw}, data0[]{31}, id = 41, inst = 42;
    uint b22[]{0}, b1[]{0, 0, 0, 0xabcdef01u};
    b16[16] = outer;
    b16[9] = inner;
    b16[10] = next;
    b16[11] = last;
""" + body[1] + f"return {body[2]} == x && {body[3]} == y;\n}}\n" + """
static_assert(run(1, 1, 1, 1, 2));
static_assert(run(0x7fc00000u, 0x80000000u, 1, 3, 42));
""" + f"static_assert(run(0, 0, 0, {fallback}, 42));"
        if upper:
            code += "\nstatic_assert(run(0, 0, 0, 4, 42, 0, 1));"
        for raw, expected in cases:
            code += f"\nstatic_assert(run(0, 1, 1, {expected}, 42, {raw}u));"
        self.compile_join(code)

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
