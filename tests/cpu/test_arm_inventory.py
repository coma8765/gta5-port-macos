"""Synthetic inventory records, no guest inputs."""
from importlib.util import find_spec
from pathlib import Path
from random import Random
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_inventory import Invalid, summarize


def fixture(seq):
    return f"""ARM_NATIVE {seq} 1 1 {seq * 100} 2 1 0 0 0
ARM_MEMORY {seq} 100 4 0 1 1 1 2 1 1 1 0 0 0 1 1
ARM_STACK_CHECKS {seq} 1 0 1 0 0 0
ARM_PROVEN {seq} 1 0 2 16
ARM_ACCESS {seq} stack 2 2 0 0 16
ARM_ACCESS {seq} fixed 1 1 0 0 8
ARM_ACCESS {seq} affine 2 1 0 0 16
ARM_ACCESS {seq} arbitrary 3 4 1 1 48
ARM_DYNAMIC {seq} stack 0 0 0 0 0
ARM_DYNAMIC {seq} fixed 0 0 0 0 0
ARM_DYNAMIC {seq} replacing 1 1 0 0 8
ARM_DYNAMIC {seq} indexed 1 2 1 1 32
ARM_DYNAMIC {seq} changing 0 0 0 0 0
ARM_DYNAMIC {seq} object 1 1 0 0 8
ARM_DYNAMIC {seq} first 0 0 0 0 0
ARM_DYNAMIC {seq} other 0 0 0 0 0
ARM_GRAPH_ACCESS {seq} 3 object 1 8
ARM_CHECK_NS {seq} 22 23
ARM_ARENA_ACTIVITY {seq} maps=1 unmaps=0 rollbacks=0 protects=0 fences={seq} releases=0 watches=0 write_ranges=0 read_ranges=0
"""


@unittest.skipUnless(find_spec('capstone'), 'native inventory requires Capstone')
class InstructionBoundaries(unittest.TestCase):
    def test_byte_oracle(self):
        from arm_native import ordered_sites

        def check(sizes, targets):
            overlap = any(pc+j in sizes or pc+j in targets
                          for pc, size in sizes.items() for j in range(1, size))
            if overlap:
                with self.assertRaisesRegex(ValueError, '^overlapping instructions$'):
                    ordered_sites(sizes, targets)
            else:
                self.assertEqual(ordered_sites(sizes, targets), sorted(sizes))

        far = 1 << 46
        sizes = {far: 15, 101: 1, 100: 1, 102: 15}
        check(sizes, {0, 100, 101, 102, 117, 119, far, far+15, far+99})
        for offset in range(1, 15):
            check(sizes, {far+offset})
            check({**sizes, 102+offset: 1}, set())

        rng = Random(1732)
        for _ in range(2048):
            pcs = rng.sample(range(100, 356), rng.randrange(12))
            check({pc: rng.randint(1, 15) for pc in pcs},
                  set(rng.sample(range(80, 380), rng.randrange(12))))

    def test_interior_publications_and_branches(self):
        from arm_native import inventory

        def row(pc, data):
            return dict(pc=pc, hex=data, sources=['fixture'])

        for data in ('0fa2', '0f31', '66'*7 + '0f1f840000000000'):
            # CPUID, unsupported RDTSC and a 15-byte NOP all reserve their bytes.
            for extra in (row(101, ''), row(98, 'eb01')):
                with self.subTest(data=data, extra=extra), self.assertRaisesRegex(
                        ValueError, '^overlapping instructions$'):
                    inventory([row(100, data), extra], 2, allow_empty=True)
        # The truncated second publication decodes nothing but still has an entry.
        with self.assertRaisesRegex(ValueError, '^overlapping instructions$'):
            inventory([row(100, 'b80f000000'), row(101, '0f')], 2)
        with self.assertRaisesRegex(ValueError, '^overlapping instructions$'):
            inventory([row(100, '6690'), row(101, '90')], 2)

    def test_checked_gap_and_duplicate_output(self):
        from arm_native import emit, inventory
        from arm_static import discover

        data = bytes.fromhex('90900fa290c3')
        retained = {}
        discover(data, 100, 100, instructions=retained)
        for trained in (False, True):
            source = dict(retired=1) if trained else dict(sources=['fixture'])
            row = dict(pc=100, hex=data.hex(), **source)
            rows = [dict(row, pc=101, hex='90'), row, row]
            outputs = []
            for instructions in (None, retained):
                stats = {}
                blocks, spans, observed = inventory(rows, len(rows), instructions=instructions, stats=stats)
                self.assertEqual(stats, dict(lowered=4, cpuid=1, ud2=0, unsupported=0))
                self.assertEqual(list(blocks), [100, 104] if trained else [100, 101, 104])
                self.assertEqual(spans, [(100, data[:2]), (104, data[4:])])
                self.assertEqual(observed, {100, 101})
                outputs.append(list(emit(blocks, spans, observed)))
            self.assertEqual(*outputs)


class InventoryTest(unittest.TestCase):
    def test_totals(self):
        data = fixture(1) + fixture(2) + fixture(3)
        stats = summarize(data.splitlines(), 2, 3)
        self.assertEqual(stats['total'], dict(accesses=16, validations=16, refills=2, denials=2, bytes=176))
        self.assertEqual(stats['memory']['direct_hits'], 8)
        self.assertEqual(stats['graphs'][3]['object']['accesses'], 2)
        self.assertEqual(stats['timing']['invalidation_ns'], 46)
        self.assertEqual(stats['activity']['fences'], 2)
        self.assertEqual(stats['activity']['maps'], 0)
        self.assertEqual(summarize(data.splitlines(), 1, 1)['activity']['maps'], 1)

    def test_fixed_page_subset(self):
        data = fixture(1).replace('fixed 1 1 0 0 8', 'fixed 4 3 0 1 32').replace(
            'ARM_MEMORY 1 100 4', 'ARM_MEMORY 1 100 7')
        lines = (data + "ARM_FIXED 1 2 1 3 24\n").splitlines()
        stats = summarize(lines, 1, 1)
        self.assertEqual(stats['fixed_pages']['accesses'], 3)
        self.assertEqual(stats['total']['accesses'], 11)
        for bad in ('ARM_FIXED 1 2 1 5 40', 'ARM_FIXED 1 3 1 3 24'):
            with self.assertRaises(Invalid):
                summarize([*lines[:-1], bad], 1, 1)

    def test_arena_subsets(self):
        rows = fixture(2).replace('ARM_MEMORY 2 100 4', 'ARM_MEMORY 2 100 6')
        for kind in ('indexed', 'replacing', 'fixed', 'stack', 'object', 'changing', 'first', 'other', 'literal'):
            count = int(kind in ('object', 'literal'))
            rows += f'ARM_ARENA_ACCESS 2 {kind} {count} {count} {8*count}\n'
        rows += 'ARM_ARENA_GRAPH 2 3 object 1 8\n'
        data = fixture(1) + rows
        stats = summarize(data.splitlines(), 2, 2)
        self.assertEqual(stats['total']['accesses'], 8)
        self.assertEqual(stats['memory']['direct_hits'], 6)
        self.assertEqual(stats['arena']['literal']['bytes'], 8)
        self.assertEqual(stats['arena_graphs'][3]['object']['accesses'], 1)
        for old, new in [('ARENA_ACCESS 2 indexed', 'MISSING 2 indexed'),
                         ('ARENA_GRAPH 2 3', 'ARENA_GRAPH 2 4'),
                         ('ARM_MEMORY 2 100 6', 'ARM_MEMORY 2 100 7'),
                         ('ARENA_ACCESS 2 literal 1', 'ARENA_ACCESS 2 literal 0')]:
            with self.subTest(old=old), self.assertRaises(Invalid):
                summarize(data.replace(old, new).splitlines(), 2, 2)

    def test_fixed_and_arena(self):
        rows = fixture(1).replace('fixed 1 1 0 0 8', 'fixed 4 3 0 1 32').replace(
            'ARM_MEMORY 1 100 4', 'ARM_MEMORY 1 100 9')
        rows += 'ARM_FIXED 1 2 1 3 24\n'
        for kind in ('indexed', 'replacing', 'fixed', 'stack', 'object', 'changing', 'first', 'other', 'literal'):
            count = int(kind in ('object', 'literal'))
            rows += f'ARM_ARENA_ACCESS 1 {kind} {count} {count} {8*count}\n'
        rows += 'ARM_ARENA_GRAPH 1 3 object 1 8\n'
        stats = summarize(rows.splitlines(), 1, 1)
        self.assertEqual(stats['total']['accesses'], 11)
        self.assertEqual(stats['fixed_pages']['accesses'], 3)
        self.assertEqual(stats['arena']['literal']['accesses'], 1)
        self.assertEqual(stats['memory']['direct_hits'], 9)
        # Only one fixed read remains after subtracting three page hits.
        with self.assertRaises(Invalid):
            summarize(rows.replace('literal 1 1 8', 'literal 2 2 16').splitlines(), 1, 1)

    def test_inconsistent(self):
        for old, new in [
            ('ARM_NATIVE 2 1 1 200', 'ARM_NATIVE 2 1 1 201'),
            ('ARM_STACK_CHECKS 2 1', 'ARM_STACK_CHECKS 2 2'),
            ('ARM_DYNAMIC 2 first', 'ARM_DYNAMIC 2 object'),
            ('ARM_DYNAMIC 2 first', 'MISSING 2 first'),
            ('ARM_DYNAMIC 2 indexed 1 2 1 1 32', 'ARM_DYNAMIC 2 indexed 1 2 1 1 31'),
            ('ARM_PROVEN 2 1 0 2', 'ARM_PROVEN 2 1 0 3'),
            ('ARM_MEMORY 2 100 4', 'ARM_MEMORY 2 100 5'),
            ('ARM_GRAPH_ACCESS 2', 'ARM_GRAPH_ACCESS 2 1 object 1 8\nARM_GRAPH_ACCESS 2'),
            ('fences=2', 'fences=0'),
            ('ARM_CHECK_NS 2 22', 'ARM_CHECK_NS 2 -1'),
        ]:
            with self.subTest(old=old, new=new), self.assertRaises(Invalid):
                summarize((fixture(1) + fixture(2).replace(old, new)).splitlines(), 2, 2)
        with self.assertRaises(Invalid):
            summarize(fixture(2).splitlines(), 2, 2)
        with self.assertRaises(Invalid):
            summarize(fixture(1).splitlines(), 1, 2)


if __name__ == '__main__':
    unittest.main()
