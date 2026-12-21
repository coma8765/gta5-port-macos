"""Generated VOP1 SDWA disassembly tests."""
import unittest

from reference_disassembly import complete, sdwa_move


class Tests(unittest.TestCase):
    def test_forms(self):
        for mode, src in [(0x16, '-v7'), (0x26, '|v7|'), (0x96, '-s7')]:
            d = bytes([249,2,8,126,7,6,mode,0])
            self.assertIn('v4, '+src+' ', sdwa_move(d))
            self.assertEqual(sdwa_move(d).count('0x'),8)

    def test_mixed(self):
        d = bytes.fromhex('f902087e07062600')
        line = 's_nop 0 ; encoding: [0x00,0x00,0x80,0xbf]'
        code = d + bytes.fromhex('000080bf') + d
        self.assertEqual(complete(code,[line],{0,4,12,16}), [sdwa_move(d),line,sdwa_move(d)])
        for gaps in [{0,4,12}, {0,4,8,12}, set()]:
            with self.assertRaises(ValueError):
                complete(code,[line],gaps)
        for index in [0,1,2,3,5,6,7]:
            invalid = bytearray(d)
            invalid[index] ^= 1
            with self.assertRaises(ValueError):
                sdwa_move(invalid)


if __name__ == '__main__':
    unittest.main()
