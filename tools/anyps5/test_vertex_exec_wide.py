"""Generated EXECZ x16 controls. Set PS5_TEST_SHADER_PROBE to the offline probe."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

import test_vertex_nlt as vertex
from test_vertex_nlt import LOAD_WAIT, VM_WAIT, mov, quad_arm


# s[24:27] supplies a mandatory prefix through byte 79. The guarded
# interval [16,80) occupies s[40:55], independent of the saved mask.
PRIOR = [0xf4240f0c, 0xfa000048, LOAD_WAIT]
WIDE = [0xf4300a0c, 0xfa000010]
SECOND = [0xf4300e0c, 0xfa000050]
USE = [0x7e0a0228, 0x7e100237]
XY = [0xe0042000, 0x80021e05]  # v[30:31], s[8:11], index v5


class WideExec(unittest.TestCase):
    lower = vertex.VertexNlt.lower
    compile_join = vertex.VertexNlt.compile_join

    def test_private_words(self):
        for double in (False, True):
            prefix = [PRIOR[0], PRIOR[1] + 64*double, LOAD_WAIT]
            body = WIDE + (SECOND if double else []) + [LOAD_WAIT, USE[0], USE[1]+16*double]
            stage = self.lower(prefix + quad_arm(body, saved=106, suffix=[mov(4, 129)]))
            self.assertEqual(stage.count('[[buffer('), 1)
            end = 20 + 16*double
            self.assertEqual(re.findall(r'\? b16\[(\d+)\]', stage), list(map(str, range(4, end))))
            join = re.search(r'instance_id\]\].*?\) \{(.*?)return float4\(as_type<float>\((\w+)\), '
                             r'as_type<float>\((\w+)\)', stage, re.S)
            # Inactive lanes must not touch even one word. Independent
            # expected exports check the first and last selected indices.
            self.compile_join("""
using uint = unsigned;
constexpr bool run(uint id) {
    uint inst = 42, data[36]{};
    data[4] = 11;
    data[19] = 17;
    data[35] = 29;
    auto b16 = id ? data : nullptr;
""" + join[1] + f"""
    return {join[2]} == (id ? 11 : 0) && {join[3]} == (id ? {29 if double else 17} : 42);
}}
static_assert(run(0) && run(0));
static_assert(run(1) && run(2));
static_assert(run(0) && run(1));
""")
        body = WIDE + [LOAD_WAIT] + USE
        self.assertNotIn('[[buffer(', self.lower(quad_arm(body, compare=0x7d880a80)))
        self.assertIn('[[buffer(16)]]', self.lower(quad_arm(body, compare=0x7d860a80)))

    def test_scalar_proof(self):
        body = WIDE + [LOAD_WAIT] + USE
        arm = quad_arm(body)
        for prefix in ([], PRIOR[:-1], [PRIOR[0], PRIOR[1]-4, LOAD_WAIT],
                       [PRIOR[0]+2, *PRIOR[1:]], *(PRIOR + [mov(n, 128)] for n in range(24, 28))):
            self.lower(prefix + arm, 'SBufferLoadDwordx16')
        for altered in (WIDE + SECOND + [LOAD_WAIT], WIDE + USE + [LOAD_WAIT],
                        WIDE + [LOAD_WAIT | 0x100], WIDE, WIDE + [mov(40, 129), LOAD_WAIT],
                        [WIDE[0], WIDE[1]+2, LOAD_WAIT], [0xf430050c, WIDE[1], LOAD_WAIT]):
            self.lower(PRIOR + quad_arm(altered), 'SBufferLoadDwordx16')
        self.lower(PRIOR + quad_arm(body, saved=48), 'SBufferLoadDwordx16')
        longer = [PRIOR[0], PRIOR[1]+64, LOAD_WAIT]
        for second in ([SECOND[0]-256, SECOND[1]], [SECOND[0], SECOND[1]-4],
                       [SECOND[0]+2, SECOND[1]], [*XY, *SECOND]):
            self.lower(longer + quad_arm(WIDE + second + [LOAD_WAIT]), 'SBufferLoadDwordx16')
        self.lower(PRIOR + arm[:-1] + [arm[-1]+2], 'SCbranchExecz')
        for use in USE:
            self.lower(PRIOR + arm + [use], 'VMovB32')

    def test_formatted_bypass(self):
        body = XY + WIDE + XY[:1] + [XY[1]+0x200, 0xbf8c0071, USE[0], VM_WAIT, USE[1]]
        arm = quad_arm(body)
        for prefix in ([], [XY[0], XY[1]+0x10000, VM_WAIT]):
            error = self.lower(PRIOR + prefix + arm, 'SBufferLoadDwordx16')
            self.assertIn('requires unconditional formatted views', error)
        prefix = PRIOR + XY + [VM_WAIT]
        stage = self.lower(prefix + arm)
        self.assertEqual(stage.count('[[buffer('), self.lower(prefix).count('[[buffer('))
        # LGKM(0) retires the scalar words but VM(1) leaves v32 pending.
        body[7] = 0x7e0a0320
        self.lower(prefix + quad_arm(body), 'VMovB32')

    def test_rgba_coverage(self):
        # Different vertex indices on the mandatory and guarded reads.
        # Reuse the binding only. Z and W must come from the second record.
        prefix = PRIOR + XY + [VM_WAIT]
        rgba = [0xe00c2000, 0x80022008]  # v[32:35], s[8:11], index v8
        body = WIDE + rgba + [0xbf8c0070, 0x7e0a0323, 0x7e100322]
        stage = self.lower(prefix + quad_arm(body))
        self.assertEqual(stage.count('[[buffer('), self.lower(prefix).count('[[buffer('))
        join = re.search(r'const uint2 shape0 = shapes\[0\];(.*?)return float4\(as_type<float>\((\w+)\), '
                         r'as_type<float>\((\w+)\)', stage, re.S)
        self.compile_join("""
using uint = unsigned;
constexpr bool lane(uint id, uint inst, uint x, uint y) {
    struct { uint x, y; } shape0{4, 2};
    uint b16[20]{}, data0[]{1,2,3,4, 5,6,7,8};
""" + join[1] + f"""
    return {join[2]} == x && {join[3]} == y;
}}
static_assert(lane(0,1,0,1) && lane(1,0,4,3));
static_assert(lane(1,1,8,7) && lane(1,2,0,0));
""")
        # A different descriptor, displacement, pending VM destination or
        # a stale direct word must not borrow the old binding.
        for n in range(8, 12):
            self.lower(prefix + [mov(n, 128)] + quad_arm(body), 'SBufferLoadDwordx16')
        # Replacing all four words by a retired table entry also changes
        # provenance, even though the instruction still names s[8:11].
        self.lower(prefix + [0xf408020f, 0xfa000000, LOAD_WAIT] + quad_arm(body),
                   'SBufferLoadDwordx16')
        for op, change in ((2, 4), (3, 1 << 16)):
            bad = body.copy()
            bad[op] += change
            self.lower(prefix + quad_arm(bad), 'SBufferLoadDwordx16')
        self.lower(prefix + quad_arm(body[:4] + [0xbf8c0071] + body[5:]), 'VMovB32')
        self.lower(prefix + quad_arm(body, saved=8), 'SBufferLoadDwordx16')
        self.lower(prefix + quad_arm(body)[:-1] + [0xbefe0418], 'SCbranchExecz')

    def test_paired_views(self):
        # Two conditional XY roots, independently of the XYZW root.
        xy2 = [XY[0], XY[1]+0x10200]
        rgba = [0xe00c2000, 0x80072208]
        prefix = [PRIOR[0], PRIOR[1]+64, LOAD_WAIT, XY[0], XY[1]+0x50000, VM_WAIT]
        arm = quad_arm(XY + WIDE + SECOND + xy2 + rgba + [0xbf8c0070] + USE)
        for prior, missing in (([], 2), (XY+[VM_WAIT], 1), (xy2+[VM_WAIT], 1)):
            failure = self.lower(prefix + prior + arm, 'SBufferLoadDwordx16')
            self.assertIn(f'({missing} missing)', failure)
        full = prefix + XY + xy2 + [VM_WAIT]
        self.assertEqual(self.lower(full + arm).count('[[buffer('), self.lower(full).count('[[buffer('))

    def test_record_extent(self):
        # Exercise the actual binder independently of the emitted source.
        source = """
#include "archive_bindings.hpp"
using namespace archive_graphics;
using namespace ps5::gpu;
int main() {
    std::array<uint8_t,32> bytes{};
    for (unsigned width : {2u,4u}) {
        IndexedBuffer view{{-1,0},4*width,width};
        const std::array<Word,4> rgba{0x1000,16u<<16,2,0x4dfac};
        Snapshot memory[]{{0x1000,bytes}};
        auto bound = indexed_view(view,rgba,memory);
        if (bound.bytes.size() != 32 || bound.records != 2 || bound.stride != 16) return 1;
        for (unsigned size : {16u,24u,31u}) {
            memory[0].data = std::span(bytes).first(size);
            try { indexed_view(view,rgba,memory); }
            catch (const Error& e) { if (std::string_view(e.reason) == "missing_range") continue; }
            return 2;
        }
        memory[0].data = bytes;
        auto narrow = rgba;
        narrow[1] = 8u<<16;
        try { indexed_view(view,narrow,memory); }
        catch (const Error& e) { if (std::string_view(e.reason) == "buffer_bounds") continue; }
        return 3;
    }
}
"""
        here = Path(__file__).resolve().parent
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / 'extent'
            env = os.environ.copy()
            if sys.platform == 'darwin' and not env.get('SDKROOT'):
                env['SDKROOT'] = subprocess.check_output(
                    ['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
            subprocess.run([os.environ.get('PS5_TEST_CXX', 'c++'), '-std=c++23', '-I', here,
                            '-I', here.parents[1]/'src', '-I', here.parents[1]/'include',
                            '-x', 'c++', '-', '-o', exe], input=source, text=True, check=True, env=env)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
