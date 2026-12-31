"""Static discovery must retain exactly the facts used by native lowering."""
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import sys
import unittest
import weakref
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_entries
import arm_native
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

    def test_stale_or_truncated_shape(self):
        instructions = {}
        rows = discover(bytes.fromhex('48 89 d8 c3'), BASE, BASE, instructions=instructions)
        for raw in ('4889', '4889c8c3', '4889d8c390'):
            with self.assertRaisesRegex(ValueError, 'stale static'):
                inventory([dict(rows[0], hex=raw)], 1, instructions=instructions)


class PlanningBoundary(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.image = self.root / 'image'

    def plan(self, args, **kwargs):
        class Marker:
            pass

        class Planned(Exception):
            pass

        live = weakref.WeakSet()
        spans = []

        def track(rows, *args, **kwargs):
            for row in rows:
                row['marker'] = Marker()
                live.add(row['marker'])
            self.assertTrue(live)
            result = inventory(rows, *args, **kwargs)
            spans.append(result[1])
            return result

        def check(blocks):
            if '--static' in args:
                self.assertEqual(len(live), 0)
            raise Planned

        # Use plain functions so mock call histories cannot retain the rows.
        argv = ['arm_native', *map(str, args), '--output', str(self.root / 'out')]
        with patch.object(sys, 'argv', argv), patch.object(arm_native, 'inventory', track), \
                patch.object(arm_native, 'continuations', check), self.assertRaises(Planned):
            arm_native.main(**kwargs)
        return spans

    def test_static_callbacks_and_checked_gap(self):
        def provider(data, base, view):
            view.callbacks[3].add(('qsort', 3, 0))
            return [(3, 'callback')]

        self.image.write_bytes(bytes.fromhex('90 0fa2 c3'))
        units = SimpleNamespace(entries=arm_entries.Table(), library=False)
        spans = self.plan(['--static', self.image, '--base', BASE, '--entry', BASE],
                          providers=[provider], units=units)
        self.assertEqual(spans, [[(BASE, b'\x90'), (BASE + 3, b'\xc3')]])
        self.assertEqual(units.entries.callbacks, {BASE: [(3, 'qsort', 0)]})

    def test_checked_only_library(self):
        self.image.write_bytes(bytes.fromhex('0f0b'))
        units = SimpleNamespace(entries=None, library=True, pages=[])
        self.assertEqual(self.plan(['--static', self.image, '--base', BASE, '--entry', BASE],
                                   units=units), [[]])

    def test_trained_startup_keeps_ranked_rows(self):
        row = dict(id=0, pc=BASE, insns=1, hex='90', retired=10)
        (self.root / 'blocks.jsonl').write_text(json.dumps(row) + '\n')
        sites = self.root / 'sites'
        sites.write_text(f'0\t{BASE}\t1\t90\n1\t{BASE + 2}\t1\tc3\n')
        spans = self.plan(['--profile', self.root, '--warm-sites', sites, '--include-startup'])
        self.assertEqual(spans, [[(BASE, b'\x90')], [(BASE, b'\x90'), (BASE + 2, b'\xc3')]])


if __name__ == '__main__':
    unittest.main()
