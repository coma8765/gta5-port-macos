"""Reference checks with generated instruction sequences and synthetic readbacks."""
from uniform_reference import evaluate, verify, half
import struct
import unittest


def instructions(*lines):
    # Only encoded lengths are used for branch displacements.
    return [line + ' ; encoding: [0x00,0x00,0x00,0x00]' for line in lines]


class ReferenceTest(unittest.TestCase):
    def test_packed_branch(self):
        lines = instructions(
            's_buffer_load_dword s4, s[0:3], 0x20',
            'v_mov_b32_e32 v1, 1.0',
            'v_cmp_lt_f32_e32 vcc, s4, v1',
            's_and_saveexec_b64 s[0:1], vcc',
            's_cbranch_execz 1',
            'v_add_f32_e32 v1, v1, s4',
            's_mov_b64 exec, s[0:1]',
            'v_cvt_pkrtz_f16_f32_e32 v0, v1, s4',
            'exp mrt0, v0, v0, off, off done compr vm')
        for word, expected in ((0.5, 1.5), (2., 1.)):
            self.assertEqual(evaluate(lines, word, (0.,)*4), [(expected,word,0.,1.)])
        self.assertEqual(half(1.-2**-24), 0x3bff)
        self.assertEqual(half(-1.+2**-24), 0xbbff)

    def test_scalar_iteration(self):
        lines = instructions(
            's_mov_b32 s0, 0',
            's_lshl1_add_u32 s1, s0, 1',
            's_add_i32 s0, s0, 1',
            's_cmpk_le_i32 s0, 0x2',
            's_cbranch_scc1 65532',
            'v_cvt_f32_u32_e32 v0, s1',
            's_mov_b64 s[4:5], exec',
            'v_cmpx_nlt_f32_sdwa v2, 1.0 src0_sel:DWORD src1_sel:DWORD',
            'v_mov_b32_e32 v0, 1.0',
            's_mov_b64 exec, s[4:5]',
            'exp mrt0, v0, v0, v0, v0 done vm')
        for x, expected in ((.5,5.), (1.,1.)):
            self.assertEqual(evaluate(lines,0.,(0.,)*4,xy=(x,0.)),[(expected,)*4])

    def test_readback(self):
        lines = instructions(
            'image_sample v[0:1], v[2:3], s[0:7], s[8:11] dmask:0x5 dim:SQ_RSRC_IMG_2D',
            'exp mrt0, v0, v1, v2, v3 done vm')
        data = bytearray(1024)
        for y in range(8):
            for x in range(7-y):
                struct.pack_into('<4f', data, (8*y+x)*16, 1.,0.,x+.5,y+.5)
        verify(lines,data,(255,255,0,0),.5,2)
        for byte in (0, 1023):
            damaged = data.copy()
            damaged[byte] ^= 1
            with self.assertRaises(ValueError):
                verify(lines,damaged,(255,255,0,0),.5,2)
        with self.assertRaises(ValueError):
            verify(lines,data,(255,255,0,0),.5)

    def test_typed_buffer(self):
        load = 'tbuffer_load_format_xyzw v[0:3], v4, s[12:15], 0 format:[BUF_FMT_32_32_32_32_FLOAT] idxen'
        export = 'exp mrt0, v0, v1, v2, v3 done vm'
        for index, expected in [(2, (32,36,40,44)), (1024, (0,)*4)]:
            lines = instructions(f'v_mov_b32_e32 v4, {index}', load, export)
            self.assertEqual(evaluate(lines,float,(),typed_f32=4), [expected])
            for width in (None, 1):
                with self.assertRaises(ValueError):
                    evaluate(lines,1.,(),typed_f32=width)

    def test_saved_exec(self):
        writes = ['s_mov_b64 s[2:3], exec',
                  'v_writelane_b32 v9, s2, 16',
                  'v_writelane_b32 v9, s3, 17']
        reads = ['v_readlane_b32 s4, v9, 16', 'v_readlane_b32 s5, v9, 17']
        end = ['s_mov_b64 exec, s[4:5]', 'v_mov_b32_e32 v0, 1.0',
               'exp mrt0, v0, v0, v0, v0 done vm']
        for order in (reads, reads[::-1]):
            code = instructions(*writes, *order, *end)
            self.assertEqual(evaluate(code, 0., ()), [(1.,)*4])
        with self.assertRaises(ValueError):
            evaluate(instructions(*writes, reads[0], *end), 0., ())
        with self.assertRaises(ValueError):
            evaluate(instructions(*writes, 'v_readlane_b32 s4, v9, 17', *end), 0., ())

    def test_rejections(self):
        for lines in (instructions('v_unknown v0, 0'),
                      instructions('s_buffer_load_dword s0, s[0:3], 0x4000'),
                      instructions('s_branch 65535'),
                      instructions('exp mrt0, off, off, off, off done vm'),
                      ['v_mov_b32_e32 v1, 1.0']):
            with self.assertRaises(ValueError):
                verify(lines, bytes(1024), (0,)*4, 0.)


if __name__ == '__main__':
    unittest.main()
