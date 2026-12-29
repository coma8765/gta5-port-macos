"""Reachability and inventory tests using synthetic x86-64 bytes only."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import inventory
from arm_static import discover
from audit_static_candidates import audit
from fex_regions_aot import LIMIT


BASE = 0x1000


class StaticProgram(unittest.TestCase):
    def rows(self, hexcode, **kwargs):
        return discover(bytes.fromhex(hexcode), BASE, BASE, **kwargs)

    def test_sparse_entry_and_direct_jump(self):
        image = bytes.fromhex('cc cc eb 02 cc cc 31 c0 c3')
        rows = discover(image, BASE, BASE+2)
        self.assertEqual(rows, [dict(pc=BASE+2, hex='eb02', retired=0),
                                dict(pc=BASE+6, hex='31c0c3', retired=0)])
        blocks, spans, observed = inventory(rows, len(rows))
        self.assertEqual(set(blocks), observed)
        self.assertEqual(spans, [(BASE+2, image[2:4]), (BASE+6, image[6:])])

    def test_unreachable_calls_and_loops_are_data(self):
        for suffix in ('cc 83 e9 01 75 fb c3', 'e8 01 00 00 00 c3 31 c0 c3'):
            self.assertEqual(self.rows('c3 '+suffix), [dict(pc=BASE, hex='c3', retired=0)])

    def test_speculative_targets_stay_out_of_inventory(self):
        loop = bytes.fromhex('c3 cc 83 e9 01 75 fb c3')
        call = bytes.fromhex('c3 e8 01 00 00 00 c3 31 c0 c3')
        self.assertEqual(audit(loop, BASE, BASE)['unverified_loops'], 1)
        self.assertEqual(audit(call, BASE, BASE)['unverified_calls'], 1)
        self.assertEqual(audit(call, BASE, BASE+1)['unique_candidates'], 0)
        self.assertTrue(audit(loop, BASE, BASE, limit=1)['incomplete'])
        self.assertEqual(audit(bytes.fromhex('c3 e8 00 10 00 00'), BASE, BASE)['unique_candidates'], 0)

    def test_direct_call_and_return_continuation(self):
        stats = {}
        rows = self.rows('e8 03 00 00 00 90 c3 cc 31 c0 c3', stats=stats)
        self.assertEqual({r['pc']-BASE: r['hex'] for r in rows},
                         {0: 'e803000000', 5: '90c3', 8: '31c0c3'})
        blocks, _, _ = inventory(rows, len(rows))
        self.assertEqual(blocks[BASE][0][2], [BASE+8, BASE+5])
        self.assertEqual((stats['decoded'], stats['direct'], stats['continuations']), (5, 1, 1))

    def test_indirect_call_only_has_continuation(self):
        stats = {}
        rows = self.rows('ff 15 02 00 00 00 90 c3 10 10 00 00 00 00 00 00 c3', stats=stats)
        self.assertEqual([r['hex'] for r in rows], ['ff1502000000', '90c3'])
        self.assertEqual((stats['indirect'], stats['continuations']), (1, 1))
        for jump in ('ff e0', 'ff 25 00 00 00 00', '3e ff e0'):
            self.assertEqual([r['hex'] for r in self.rows(jump+' 90 c3')], [jump.replace(' ', '')])

    def test_backedge_and_duplicate_paths(self):
        code = '90 83 e9 01 75 fb c3'
        rows = self.rows(code)
        self.assertEqual([r['hex'] for r in rows], ['90', '83e90175fb', 'c3'])
        self.assertEqual(self.rows(code), rows)
        # LOOP is relative even though Capstone omits the generic jump group.
        for op in ('e2', '75'):
            rows = self.rows(op+' 00 90 c3')
            self.assertEqual([r['pc']-BASE for r in rows], [0, 2])

    def test_external_edges_are_boundaries(self):
        stats = {}
        self.assertEqual([r['hex'] for r in self.rows('75 fc c3', stats=stats)], ['75fc', 'c3'])
        self.assertEqual(stats['external'], 1)
        self.assertEqual([r['hex'] for r in self.rows('eb 01 c3')], ['eb01'])

    def test_stops_and_checked_gap(self):
        for stop in ('cc', '0f 0b', 'f4', 'cd 80', '0f 05', 'c2 08 00', 'f3 c3'):
            self.assertEqual([r['hex'] for r in self.rows(stop+' 90 c3')], [stop.replace(' ', '')])
        rows = self.rows('90 9f 31 c0 c3')  # LAHF remains checked.
        blocks, spans, _ = inventory(rows, len(rows))
        self.assertEqual(set(blocks), {BASE, BASE+2})
        self.assertEqual([(pc, data.hex()) for pc, data in spans], [(BASE, '90'), (BASE+2, '31c0c3')])

    def test_budget_includes_decode_failures(self):
        stats = {}
        self.assertEqual(self.rows('90 eb fd', limit=1, stats=stats)[0]['hex'], '90')
        self.assertEqual(stats['capped'], 1)
        self.assertEqual(len(self.rows('90 eb fd', limit=2, stats=stats)), 1)
        self.assertEqual(stats['capped'], 0)
        self.assertEqual(self.rows('0f', stats=stats), [])
        self.assertEqual((stats['invalid'], stats['decoded']), (1, 0))
        self.assertEqual([r['hex'] for r in self.rows('74 01 c3 0f', limit=2, stats=stats)], ['7401'])
        self.assertEqual((stats['invalid'], stats['capped']), (1, 1))
        self.assertEqual([r['hex'] for r in self.rows('90 e8 00 00')], ['90'])
        rows = self.rows('90 '*129 + 'c3')
        self.assertEqual([len(r['hex'])//2 for r in rows], [64, 64, 2])

    def test_invalid_ranges_and_overlaps(self):
        for data, base, entry, limit in (
                (b'', BASE, BASE, 1), (b'X', 0, 0, 1), (b'X', BASE, BASE-1, 1),
                (b'X', BASE, BASE+1, 1), (b'XX', LIMIT-1, LIMIT-1, 1),
                (b'X', BASE, BASE, 0), (b'X', BASE, BASE, 1.5)):
            with self.assertRaises(ValueError):
                discover(data, base, entry, limit)
        self.assertEqual(discover(b'\xc3', LIMIT-1, LIMIT-1)[0]['pc'], LIMIT-1)
        # A backward target inside MOV, then a MOV spanning a prior target.
        for image in ('b8 01 00 00 00 eb fa', '75 02 b8 01 c3 00 00 c3'):
            with self.assertRaisesRegex(ValueError, 'overlapping'):
                self.rows(image)


if __name__ == '__main__':
    unittest.main()
