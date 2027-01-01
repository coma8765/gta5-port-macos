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


# An unconditional x4 from s[36:37]+80 into s[48:51], then x2 at +88.
# The nested copy uses a distinct descriptor destination s[60:63].
PRIOR = [0xf4080c12, 0xfa000050, LOAD_WAIT, 0xf4240d18, 0xfa000058, LOAD_WAIT]
RAW = [0xf4080f12, 0xfa000050, LOAD_WAIT]
PAIR = [0xf4241a9e, 0xfa000058, LOAD_WAIT]


QUAD = [0xf428000c, 0xfa000020]  # s[0:3] from s[24:27] + 32


def quad_arm(body, compare=0x7d820a80, saved=22, suffix=()):
    # 0 < id (unsigned), SAVEEXEC, EXECZ to the common suffix.
    return [compare, 0xbe80246a | saved << 16, 0xbf880000 | len(body),
            *body, *suffix, 0xbefe0400 | saved]


def standalone(body):
    # 0 < v5, save EXEC under VCC and take max(0, v5) in the active arm.
    return [0x7c020a80, SAVE, 0xbf880001 + len(body), 0x20000a80, *body, RESTORE]


# Independent arithmetic between issue and each LGKM drain.
MUL, MAC = 0x10040b08, 0x3e040b08
RELOAD = [*RAW[:2], MUL, MAC, LOAD_WAIT, *PAIR[:2], MUL, MAC, LOAD_WAIT, 0x7e0a026a, 0x7e10026b]


def paired(inner=(), suffix=(), replacements=(0x7e0a0308, 0x7e0a0281)):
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
            *NLT, SAVE, 0xbf880001 + len(inner), *inner, replacement, RESTORE, *suffix,
        ]

    left, right = arm(12, 160, replacements[0]), arm(24, 96, replacements[1])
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
            return stage
        for step in ('ir32', 'ir64', 'direct_msl'):
            self.assertIn(f'\t{step}\tok\t', stage)
        self.assertIn('\tmetal\tskipped', stage)
        return stage

    def test_direct_quad_join(self):
        # A mandatory prefix ending at byte 48 covers the conditional
        # [32,48). Exercise every word, including a VCC save and a common
        # scalar suffix before the actual EXEC restore.
        prior = [0xf4200c0c, 0xfa00002c, LOAD_WAIT]
        for first in (0, 2):
            body = [*QUAD, 0xbf8c0070, 0x7e0a0200 + first, 0x7e100201 + first]
            stage = self.lower(prior + quad_arm(body, saved=106, suffix=[mov(4, 129)]))
            self.assertEqual(stage.count('[[buffer('), 1)
            self.assertEqual(re.findall(r'\? b16\[(\d+)\]', stage), ['8', '9', '10', '11'])
            match = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                              r'as_type<float>\((\w+)\)', stage, re.S)
            # Evaluate empty, mixed and full lane sets. A null binding on
            # every inactive lane catches even a single hoisted dereference.
            self.compile_join("""
using uint = unsigned;
constexpr bool lane(uint id, uint x, uint y) {
    uint inst = 71, data[12]{0,0,0,0,0,0,0,0,11,13,17,19};
    auto b16 = id ? data : nullptr;
""" + match[1] + f"return {match[2]} == x && {match[3]} == y;" + """
}
constexpr bool wave(uint a, uint b, uint x, uint y) {
    return lane(a, a ? x : 0, a ? y : 71) && lane(b, b ? x : 0, b ? y : 71);
}
""" + ''.join(f'static_assert(wave({a}, {b}, {11 if not first else 17}, {13 if not first else 19}));\n'
              for a, b in ((0, 0), (0, 1), (1, 0), (1, 2))))
        # Proven empty needs no binding. Proven full can issue normally.
        body = [*QUAD, LOAD_WAIT, 0x7e0a0200]
        self.assertNotIn('[[buffer(', self.lower(quad_arm(body, compare=0x7d880a80)))
        self.assertIn('[[buffer(16)]]', self.lower(quad_arm(body, compare=0x7d860a80)))
        self.lower(prior + quad_arm([*QUAD, MUL, LOAD_WAIT, 0x7e0a0203]))

    def test_direct_quad_rejection(self):
        prior = [0xf4280c0c, QUAD[1], LOAD_WAIT]
        body = [*QUAD, LOAD_WAIT, 0x7e0a0200]
        arm = quad_arm(body)
        # Neither a later mandatory read nor a second conditional read
        # establishes an already retired binding at this issue point.
        for tail in ([], prior, arm):
            failure = self.lower(arm + tail, 'SBufferLoadDwordx4')
            self.assertIn('guarded scalar x4 requires a covering unconditional buffer prefix', failure)
        for prefix in ([prior[0], prior[1]-4, LOAD_WAIT], [prior[0]+2, *prior[1:]],
                       prior[:-1], *(prior + [mov(n, 128)] for n in range(24, 28))):
            self.lower(prefix + arm, 'SBufferLoadDwordx4')
        for bad, op in [
            ([QUAD[0] | (20 << 6), *body[1:]], 'SBufferLoadDwordx4'),  # saved EXEC
            ([QUAD[0] | (24 << 6), *body[1:]], 'SBufferLoadDwordx4'),  # descriptor
            ([QUAD[0], QUAD[1]+2, *body[2:]], 'SBufferLoadDwordx4'),
            ([*QUAD, LOAD_WAIT | 0x100], 'SWaitcnt'),
            (QUAD, 'SMovB64'),
            ([*QUAD, mov(1, 128), LOAD_WAIT], 'SMovB32'),
            ([*body, mov(22, 128)], 'SMovB32'),
            ([*QUAD, *body], 'SBufferLoadDwordx4'),
        ]:
            self.lower(prior + quad_arm(bad), op)
        self.lower(prior + arm[:-1] + [RESTORE+2], 'SCbranchExecz')
        for reg in range(4):
            use = [0x7e0a0200 + reg]
            prefix = prior + [mov(reg, 129)]
            self.lower(prefix + quad_arm(QUAD + use + [LOAD_WAIT]), 'VMovB32')
            self.lower(prefix + arm + use, 'VMovB32')

    def test_guarded_join(self):
        stage = self.lower(paired())
        # Check the reads themselves are conditional, then evaluate the emitted
        # helper, both EXEC selections and the outer join as constant expressions.
        for guard in ('(rdna_compare(0u, b1[0], 13u))', '(!(rdna_compare(0u, b1[0], 13u)))'):
            self.assertIn(guard + ' && ', stage)
        self.assertEqual(stage.count(', 0u, 14u)'), 2)
        self.check_join(stage)

    def test_nested_reload(self):
        # Distinguish both VCC arms and both halves of the nested x2.
        stage = self.lower(PRIOR + paired(RAW + PAIR, replacements=(0x7e0a026a, 0x7e0a026b)))
        control = self.lower(PRIOR + paired())
        self.assertEqual(stage.count('[[buffer('), control.count('[[buffer('))
        for guard in ('(rdna_compare(0u, b2[0], 13u))', '(!(rdna_compare(0u, b2[0], 13u)))'):
            self.assertEqual(stage.count(guard + ' && (rdna_compare(word'), 6)
        for slot in ('b28[0]', 'b28[3]', 'b0[0]', 'b0[1]'):
            self.assertEqual(stage.count(' ? ' + slot + ' : 0u;'), 2)
        self.check_join(stage)
        self.lower(PRIOR[:3] + paired(RAW, replacements=(0x7e0a023c, 0x7e0a023f)))

    def test_nested_rejection(self):
        both = RAW + PAIR
        # No coverage, adjacent range, different pointer, stale pointer halves.
        for prior in ([], [PRIOR[0], PRIOR[1]+16, LOAD_WAIT], [PRIOR[0]+1, *PRIOR[1:]],
                      PRIOR + [mov(36, 128)], PRIOR + [mov(37, 128)]):
            self.lower(prior + paired(both), 'SLoadDwordx4')
        for prior in (PRIOR[:3], [*PRIOR[:4], PRIOR[4]+4, LOAD_WAIT]):
            self.lower(prior + paired(both), 'SBufferLoadDwordx2')
        self.lower(PRIOR + paired([0xf4080512, *RAW[1:]]), 'SLoadDwordx4')  # overlaps save
        self.lower(PRIOR + paired(RAW + [PAIR[0]+2, *PAIR[1:]]), 'SBufferLoadDwordx2')
        self.lower(PRIOR + paired(RAW[:2] + PAIR), 'SBufferLoadDwordx2')
        self.lower(PRIOR + paired(both[:-1]), 'VMovB32')
        for index in (2, 5):
            partial = both.copy()
            partial[index] |= 0x100
            self.lower(PRIOR + paired(partial), 'SWaitcnt')
        for reg in (60, 63, 106, 107):
            use = [0x7e0a0200 | reg]
            self.lower(PRIOR + paired(both, suffix=use), 'VMovB32')
            self.lower(PRIOR + paired(both) + use, 'VMovB32')
        # The alternate must establish its own address and use its own X.
        alternate = PRIOR + paired(both)
        alternate[len(alternate)-1-alternate[::-1].index(RAW[1])] += 4
        self.lower(alternate, 'SLoadDwordx4')
        stale = PRIOR + paired(both)
        stale[stale.index(NLT[1])] = 0x86060008
        self.lower(stale, 'SLoadDwordx4')
        wrong = PRIOR + paired(both)
        wrong[wrong.index(RESTORE)] += 2
        self.lower(wrong, 'SCbranchVccz|SCbranchExecz')

    def test_payload_subspan(self):
        # Keep the same descriptor but vary the indirect slot's starting byte.
        # Only the two requested words may be read, even at the upper boundary.
        for opcode, first in [(0xf4281018, 0), (0xf4281018, 2),
                              (0xf42c1018, 3), (0xf4301018, 14)]:
            prior = PRIOR[:3] + [opcode, PAIR[1] - 4*first, LOAD_WAIT]
            stage = self.lower(prior + paired(RAW + PAIR, replacements=(0x7e0a026a, 0x7e0a026b)))
            self.assertEqual(stage.count('[[buffer('), self.lower(prior + paired()).count('[[buffer('))
            self.assertEqual(re.findall(r'\? b0\[(\d+)\]', stage), [str(first), str(first+1)] * 2)
            self.check_join(stage, first)

    def test_uncovered_payload(self):
        # A four-byte overlap at either end, a disjoint later range, and a
        # descriptor without payload coverage must all fail at the pair.
        for delta in (-16, -12, 4, 8, 64):
            prior = PRIOR[:3] + [0xf4281018, PAIR[1]+delta, LOAD_WAIT]
            self.lower(prior + paired(RAW + PAIR), 'SBufferLoadDwordx2')
        # A different table entry supplies the right byte offsets.
        other = [0xf4080e12, PRIOR[1]+16, LOAD_WAIT, 0xf428101c, PAIR[1], LOAD_WAIT]
        self.lower(PRIOR[:3] + other + paired(RAW + PAIR), 'SBufferLoadDwordx2')
        # A later matching access behind another EXECZ can also be skipped.
        self.lower(PRIOR[:3] + paired(RAW + PAIR) + paired(RAW + PAIR), 'SBufferLoadDwordx2')
        wide = PRIOR[:3] + [0xf4281018, PAIR[1]-8, LOAD_WAIT]
        self.lower(wide + paired(RAW + PAIR[:-1]), 'VMovB32')
        self.lower(wide + paired(RAW + PAIR, suffix=[0x7e0a026b]), 'VMovB32')

    def test_standalone_reload(self):
        # Recycle the original descriptor destination. Its reaching pointer
        # and the immutable binding remain intact.
        prior = PRIOR + [mov(48, 128)]
        stage = self.lower(prior + standalone(RELOAD))
        self.assertEqual(stage.count('[[buffer('), self.lower(prior).count('[[buffer('))
        self.assertEqual(stage.count('(rdna_compare(0u, id, 1u)) ? b'), 6)
        helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
        body = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        # Null slots on the bypass make any speculative access fail compilation.
        code = """#include <bit>
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
constexpr float fmax(float a, float b) { return a > b ? a : b; }
""" + helper[0].replace('inline ', 'constexpr ') + """
constexpr bool run(uint id, bool active) {
    uint inst = 0x3f800000u, descriptor[4]{}, payload[]{37, 53};
    auto b28 = active ? descriptor : nullptr;
    auto b0 = active ? payload : nullptr;
""" + body[1] + f'return {body[2]} == (active ? 37u : id) && {body[3]} == (active ? 53u : inst);' + """
}
static_assert(run(0x3f800000u, true));
static_assert(run(0xbf800000u, false));
static_assert(run(0u, false));
static_assert(run(0x80000000u, false));
"""
        self.compile_join(code)
        self.lower(PRIOR[:3] + standalone(RELOAD[:5] + [0x7e0a023c]))

    def test_standalone_rejection(self):
        arm = standalone(RELOAD)
        for prior in ([], PRIOR + [mov(36, 129)], PRIOR + [mov(37, 129)],
                      [PRIOR[0], PRIOR[1]+16, *PRIOR[2:]]):
            self.lower(prior + arm, 'SLoadDwordx4')
        # A retired x4 ending at the requested pair is disjoint. The x2
        # after the restore is disjoint on the opposite side as well.
        adjacent = PRIOR[:3] + [0xf4281018, PAIR[1]-16, LOAD_WAIT]
        self.lower(adjacent + arm + [PRIOR[3], PAIR[1]+8, LOAD_WAIT], 'SBufferLoadDwordx2')
        for index, replacement, op in [
            (0, 0xf4080512, 'SLoadDwordx4'),  # overlaps the saved pair
            (1, RAW[1]+4, 'SLoadDwordx4'),
            (2, 0x10040a3c, 'VMulF32'),  # pending descriptor
            (4, LOAD_WAIT | 0x100, 'SWaitcnt'),
            (5, PAIR[0]+2, 'SBufferLoadDwordx2'),
            (7, 0x10040a6b, 'VMulF32'),  # pending VCC_HI
            (9, VM_WAIT, 'SWaitcnt'),
        ]:
            bad = RELOAD.copy()
            bad[index] = replacement
            self.lower(PRIOR + standalone(bad), op)
        self.lower(PRIOR + standalone(RELOAD[:4] + RELOAD[5:]), 'SBufferLoadDwordx2')
        self.lower(PRIOR + standalone(RELOAD[:9]), 'SMovB64')
        self.lower(PRIOR + arm[:-1] + [RESTORE+2], 'SCbranchExecz')
        for reg in (60, 61, 62, 63, 106, 107):
            self.lower(PRIOR + [mov(reg, 129)] + arm + [0x7e0a0200 | reg], 'VMovB32')
        self.lower(PRIOR + arm + SELECT, 'VCndmaskB32')

    def check_join(self, stage, first=0):
        helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
        body = re.search(r'    const uint2 shape0.*?return float4\(as_type<float>\((\w+)\)', stage, re.S)
        code = """#include <bit>
using uint = unsigned;
struct uint2 { uint x, y; };
template<class T> constexpr T as_type(uint x) { return std::bit_cast<T>(x); }
""" + helper[0].replace('inline ', 'constexpr ') + """
constexpr uint run(uint gate, uint value) {
    uint b1[]{gate}, b2[]{gate}, data0[]{0, value}, inst = 42;
    uint descriptor[4]{}, payload[16]{};
    constexpr uint first = """ + str(first) + """;
    payload[first] = 42;
    payload[first+1] = 1;
    // Constant evaluation rejects even one dereference on a skipped lane.
    bool skip = as_type<float>(value) < 0;
    auto b28 = skip ? nullptr : descriptor;
    auto b0 = skip ? nullptr : payload;
    uint2 shapes[]{{1, 2}};
""" + body[0].split('return float4')[0] + 'return ' + body[1] + ';}\n'
        self.compile_join(code, [(0, 1), (0x80000000, 1), (0x3f800000, 42)])

    def compile_join(self, code, nlt_cases=()):
        for gate, replacement in nlt_cases:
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
