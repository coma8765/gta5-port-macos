"""Static discovery must retain exactly the facts used by native lowering."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_decode import Snapshot
from arm_native import emit, inventory
from arm_static import discover
from fex_regions_aot import decoder

BASE = 0x1000


class DecodedImage(unittest.TestCase):
    def test_equivalent_emission(self):
        # Two identical conditional jumps with different absolute targets,
        # RIP-relative and indexed addressing, a vector move, and a checked gap.
        image = bytes.fromhex('75 00 75 00 48 8b 05 00 00 00 00 48 8b 05 00 00 00 00 '
                              '48 8b 44 8b 08 48 8b 44 8b 08 c5 f8 10 03 53 5b 9f 90 c3')
        self.check_emission(image)

    def check_emission(self, image):
        instructions = {}
        rows = discover(image, BASE, BASE, instructions=instructions)
        for i in decoder.disasm(image, BASE):
            copy = instructions[i.address]
            self.assertEqual(copy.bytes, i.bytes)
            self.assertEqual(copy.mnemonic, i.mnemonic)
            self.assertEqual(copy.groups, tuple(i.groups))
            self.assertEqual(copy.regs_access(), tuple(map(tuple, i.regs_access())))
        expected = inventory(rows, len(rows))
        actual = inventory(rows, len(rows), instructions=instructions)
        self.assertEqual(list(emit(*actual, offsets={}, data_offsets=True, resume_all=True)),
                         list(emit(*expected, offsets={}, data_offsets=True, resume_all=True)))
        return instructions

    def test_shared_forms_keep_site_operands(self):
        # Different RIP displacements, repeated conditional jump encodings and
        # a checked instruction. Fill both caches before the final load.
        image = bytes.fromhex('48 8b 05 04 00 00 00 75 00 9f 48 8b 05 fc ff ff ff 75 00 c3')
        with patch('arm_decode.MAX_FORMS', 2):
            ins = self.check_emission(image)
        first, second = ins[BASE], ins[BASE + 10]
        self.assertIs(first.form, second.form)
        self.assertIs(first.operands[0], second.operands[0])
        self.assertEqual((first.disp, second.disp), (4, -4))
        self.assertEqual((first.operands[1].mem.disp, second.operands[1].mem.disp), (4, -4))
        first, second = ins[BASE + 7], ins[BASE + 17]
        self.assertIs(first.form, second.form)
        self.assertEqual((first.operands[0].imm, second.operands[0].imm), (BASE + 9, BASE + 19))

    def test_verified_discovery_addresses(self):
        base = 1 << 36
        image = bytes.fromhex('90 75 00 c3 cc 90 0f 0b')
        providers = (lambda *_: [(5, 'pointer')],)
        instructions = {}
        rows = discover(image, base, base, providers=providers, instructions=instructions)
        self.assertEqual(rows, discover(image, base, base, providers=providers))
        self.assertEqual([pc - base for pc in instructions], [0, 1, 3, 5, 6])
        for pc, instruction in instructions.items():
            self.assertIs(instruction.address, pc)
        self.assertEqual(instructions[base + 1].operands[0].imm, base + 3)

    def test_snapshot_checks_address_even_for_cached_encoding(self):
        snapshot = Snapshot()
        nop = next(decoder.disasm(b'\x90', 0))
        self.assertEqual(snapshot(nop._raw, 0, nop.groups, False).address, 0)
        with self.assertRaisesRegex(ValueError, 'address'):
            snapshot(nop._raw, 1 << 36, nop.groups, False)

    def test_stale_or_truncated_shape(self):
        instructions = {}
        rows = discover(bytes.fromhex('48 89 d8 c3'), BASE, BASE, instructions=instructions)
        for raw in ('4889', '4889c8c3', '4889d8c390'):
            with self.assertRaisesRegex(ValueError, 'stale static'):
                inventory([dict(rows[0], hex=raw)], 1, instructions=instructions)
        instructions[BASE] = instructions[BASE]._replace(address=BASE + 1)
        with self.assertRaisesRegex(ValueError, 'stale static'):
            inventory(rows, 1, instructions=instructions)


if __name__ == '__main__':
    unittest.main()
