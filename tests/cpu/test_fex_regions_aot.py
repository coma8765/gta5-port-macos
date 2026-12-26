"""Offline generator fixtures. Run with Capstone 5 installed."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import fex_regions_aot as generator


class AotCompiler(unittest.TestCase):
    @staticmethod
    def graph(code, limit=64, base=4096):
        raw = bytes.fromhex(code)
        return generator.region(lambda pc: raw[pc - base:pc - base + 15]
                                if base <= pc < base + len(raw) else b'', base, limit)

    def test_call(self):
        for base in (4096, 0x843fffd):
            # Direct call over a register move, return, trap and alignment byte.
            region = self.graph('e804000000 89c2 cc 90 83c001 c3', base=base)
            self.assertEqual(sorted(x - base for x in region), [0, 5, 9, 12])
            self.assertTrue(generator.useful(region))
            body = '\n'.join(generator.render([region]))
            self.assertIn('++m.calls;', body)
            self.assertIn('++m.returns;', body)
            self.assertIn(f'm.pc == {generator.literal(base + 5)}', body)
            self.assertEqual(body.count('if (!m.ready())'), 4)

    def test_unsupported(self):
        # Memory RMW, segment base, indirect call, high register byte,
        # stack adjustment on return, overlapping target, SIMD, short input.
        for code in ('830001', '648b00', 'ffd0', '88e0', 'c20800', '750189c3', '0f28c1', '48'):
            with self.subTest(code=code):
                self.assertFalse(self.graph(code))
        self.assertEqual(list(self.graph('90 0f0b 90')), [4096])
        self.assertEqual(len(self.graph('909090', limit=2)), 2)

    def test_loop_and_operand_width(self):
        region = self.graph('0fb607 83e901 75f8')
        self.assertTrue(generator.useful(region))
        self.assertEqual(region[4102][1:], ([], [4096, 4104], 5))
        body = '\n'.join(region[4096][1])
        self.assertIn('m.r[7]', body)
        self.assertIn(', 1, value)', body)
        self.assertIn('m.r[0] = ', body)

    def test_profile(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            fde = folder / 'ranges'
            fde.write_text('4096 4100\n8192 8200\n')
            (folder / 'functions.csv').write_text('owner,train,test\n1,22,60\n2,44,1\n')
            blocks = folder / 'blocks.jsonl'
            blocks.write_text(json.dumps(dict(pc=8192, hex='9090')) + '\n')
            roots, read = generator.profile_inputs(folder, fde, 1)
            self.assertEqual(roots, [8192])
            self.assertEqual(read(8193), b'\x90')
            with blocks.open('a') as f:
                print(json.dumps(dict(pc=8193, hex='cc')), file=f)
            with self.assertRaisesRegex(ValueError, 'conflicting code bytes'):
                generator.profile_inputs(folder, fde, 1)


if __name__ == '__main__':
    unittest.main()
