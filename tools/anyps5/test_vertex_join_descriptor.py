"""Generated CPU controls for a direct descriptor required after a VCC join."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import LOAD_WAIT, PAIR, PRIOR, RAW, RESTORE, mov, paired

FUTURE = PRIOR[:3]
ARMS = paired(RAW, replacements=(0x7e0a023c, 0x7e0a023f))


class JoinDescriptor(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

    def check_pointer(self, stage, control):
        # Compare the whole argument list, including address spaces and slots.
        signature = r'vertex float4 archive_vertex\((.*?)\) \{'
        match = re.search(signature, stage, re.S)
        self.assertEqual(match[1], re.search(signature, control, re.S)[1])
        body = stage[match.end():].split('return float4', 1)[0]
        declaration = re.search(r'^    const device uint\* joined_descriptor = b(\d+);$', body, re.M)
        self.assertIsNotNone(declaration)
        slot = declaration[1]
        self.assertEqual(match[1].count(f'const device uint* b{slot} [[buffer({slot})]]'), 1)
        self.assertNotIn('joined_descriptor', stage[:match.end()+declaration.start()])
        self.assertNotIn('{', body[:declaration.start()])
        self.assertNotIn('}', body[:declaration.start()])
        self.assertEqual(stage.count('joined_descriptor ='), 1)
        self.assertEqual(re.findall(r'\? joined_descriptor\[(\d+)\] : 0u;', body),
                         list('01230123'))
        return slot

    def test_join(self):
        for tail in (FUTURE, FUTURE[:2] + [0xf4080d12, 0xfa000060, LOAD_WAIT]):
            stage = self.lower(ARMS + tail)
            self.assertEqual(self.check_pointer(stage, self.lower(paired() + tail)), '28')
            helper = re.search(r'inline uint rdna_order.*?inline bool rdna_compare.*?\n}', stage, re.S)
            body = re.search(r'    const uint2 shape0.*?return float4\(as_type<float>\((\w+)\)', stage, re.S)
            # Null on skipped lanes detects even a single speculative read.
            code = """#include <bit>
using uint = unsigned;
struct uint2 { uint x,y; };
template<class T> constexpr T as_type(uint x) { return std::bit_cast<T>(x); }
""" + helper[0].replace('inline ', 'constexpr ') + """
constexpr uint run(uint gate, uint value) {
    uint b1[]{gate}, data0[]{0,value}, data[]{41,42,43,44};
    auto b28 = as_type<float>(value) < 0 ? nullptr : data;
    uint2 shapes[]{{1,2}};
""" + body[0].split('return float4')[0].replace('const device ', 'const ') + 'return ' + body[1] + ';}\n'
            self.compile_join(code, [(0, 44), (0x80000000, 44), (0x3f800000, 41)])

    def test_reassigned_slot(self):
        # Reserve the default slot with a different raw entry first.
        prefix = [FUTURE[0], FUTURE[1]+16, LOAD_WAIT]
        # Observe the actual four retired SGPRs independently of the alias.
        tail = FUTURE + [0x7e100230+j for j in range(4)]
        stage = self.lower(prefix + ARMS + tail)
        slot = self.check_pointer(stage, self.lower(prefix + paired() + tail))
        self.assertNotEqual(slot, '28')
        self.assertEqual(re.findall(r'uint r\d+ = b(\d+)\[(\d+)\];', stage),
                         [(slot, str(j)) for j in range(4)])

    def test_second_reference(self):
        second = len(ARMS)-1-ARMS[::-1].index(RAW[0])
        for field, delta in ((0, 1), (1, 4)):
            other = ARMS.copy()
            other[second+field] += delta
            # Even a second mandatory x4 cannot silently redirect the alias.
            tail = FUTURE.copy()
            tail[field] += delta
            failure = self.lower(other + FUTURE + tail, 'SLoadDwordx4')
            self.assertIn(f'at byte {56+4*second}', failure)
        # Reject a later pointer overwrite inside just the alternate.
        altered = ARMS.copy()
        altered[second] = 0xf4080912  # s[36:39] overlaps s[36:37]
        self.lower(altered + FUTURE, 'SLoadDwordx4')

    def test_outstanding_and_optional(self):
        pending = [0xf4080d12, 0xfa000060]
        for tail in (pending + FUTURE, FUTURE[:2] + pending,
                     FUTURE[:2] + pending + [LOAD_WAIT | 256],
                     [0xbf08806a, 0xbf840002] + pending + FUTURE,
                     [0xbf08806a, 0xbf840003] + FUTURE + [FUTURE[0]+1, *FUTURE[1:]],
                     [0xbf08806a, 0xbf840003] + [0xf4080912, FUTURE[1], LOAD_WAIT] + FUTURE):
            self.lower(ARMS + tail, 'SLoadDwordx4')
        # The real destination remains pending until the common drain.
        self.lower(ARMS + FUTURE[:2] + [0x7e0a0230, LOAD_WAIT], 'SLoadDwordx4')
        self.lower(ARMS + FUTURE + [0x7e0a0230])

    def test_address_and_retirement(self):
        for tail in ([], FUTURE[:2], FUTURE[:2] + [LOAD_WAIT | 256],
                     [FUTURE[0]+1, *FUTURE[1:]], [FUTURE[0], FUTURE[1]+4, LOAD_WAIT],
                     [0xf4040c12, *FUTURE[1:]], FUTURE[:2] + FUTURE,
                     [mov(36, 128)] + FUTURE, [mov(37, 128)] + FUTURE):
            self.lower(ARMS + tail, 'SLoadDwordx4')
        for n in (36, 37):
            self.lower([mov(n, 128)] + ARMS + FUTURE, 'SLoadDwordx4')
        self.lower(paired(RAW[:2]) + FUTURE, 'VMovB32')
        self.lower(paired(RAW[:2] + [LOAD_WAIT | 256]) + FUTURE, 'SWaitcnt')
        self.lower(paired(RAW, suffix=[0x7e0a023c]) + FUTURE, 'VMovB32')
        self.lower(ARMS + FUTURE + [0x7e0a023f], 'VMovB32')
        bad = ARMS.copy()
        bad[bad.index(RESTORE)] += 2
        self.lower(bad + FUTURE, 'SCbranchVccz|SCbranchExecz')

    def test_optional_match_and_payload(self):
        # An optional read cannot establish coverage. The SCC target can.
        prefix = [0xbf08806a, 0xbf840003] + FUTURE
        arm = paired(RAW + PAIR)
        self.lower(arm + prefix, 'SLoadDwordx4')
        for tail in (FUTURE, prefix + FUTURE):
            failure = self.lower(arm + tail, 'SBufferLoadDwordx2')
            self.assertIn('requires unconditional x2 coverage', failure)

    def test_exact_range(self):
        source = """
#include "archive_bindings.hpp"
using namespace archive_graphics;
using namespace ps5::gpu;
int main() {
    std::array<Word,30> users{};
    users[28] = 0x1000;
    Read reads[]{{28,80,16,true}};
    std::array<uint8_t,16> bytes{}, other{};
    Snapshot memory[]{{0x1050,bytes},{0x1050,other}};
    auto one = std::span(memory).first(1);
    if (archive_graphics::bind(reads,users,one).at(0).data.size() != 16) return 1;
    memory[0].data = std::span(bytes).first(15);
    try { archive_graphics::bind(reads,users,one); return 2; }
    catch (const Error& e) { if (std::string_view(e.reason) != "missing_range") return 4; }
    memory[0].data = bytes;
    other[15] = 1;
    try { archive_graphics::bind(reads,users,memory); return 3; }
    catch (const Error& e) { if (std::string_view(e.reason) != "overlapping_snapshot") return 5; }
}
"""
        here = Path(__file__).resolve().parent
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / 'range'
            subprocess.run([os.environ.get('PS5_TEST_CXX', 'c++'), '-std=c++23', '-I', here,
                            '-I', here.parents[1]/'src', '-I', here.parents[1]/'include',
                            '-x', 'c++', '-', '-o', exe], input=source, text=True, check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
