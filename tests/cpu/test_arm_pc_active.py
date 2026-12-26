"""Synthetic CPU interpolation and malformed-input checks."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'tools'))
from arm_pc_active import analyze

UUID = 'a'*32
CLASSES = f'ARM_PC_CLASSES {UUID}\n0 8 check\n8 12 work\n12 16 mixed\n16 20 excluded\n'
CAPTURE = f"""ARM_PC_SAMPLE 2 {UUID} 2 3 91
COUNTS 6 1 0 0
B 1 100000 20000
B 2 700000 520000
B 3 1800000 620000
S 2 104000 0 110000 20000 30000 1
S 2 203000 8 210000 30000 130000 1
S 2 403000 12 410000 130000 330000 1
S 2 503000 16 510000 330000 430000 1
S 2 605000 - 610000 430000 510000 1
S 3 1200000 4 1210000 510000 550000 0
"""


def run(capture=CAPTURE, classes=CLASSES):
    return analyze(capture.splitlines(), classes.splitlines())


class Capture(unittest.TestCase):
    def test_weighted(self):
        out = run()
        self.assertEqual(out['criterion'], 'unverified')
        a, b = out['rows']
        self.assertEqual(a['estimated_ns'], dict(check=50000, work=150000, mixed=150000,
                                                 excluded=90000, unknown=40000))
        self.assertEqual(a['gap_ns'], 20000)
        self.assertEqual(a['classified_native_ns'], 350000)
        self.assertAlmostEqual(a['check_pct'], 100/7)
        self.assertAlmostEqual(a['with_mixed_pct'], 400/7)
        self.assertAlmostEqual(a['with_unresolved_pct'], 2600/41)
        self.assertEqual(b['gap_ns'], b['owner_cpu_ns'])
        self.assertIsNone(b['check_pct'])

    def test_sleep_or_boundary_cannot_bridge(self):
        for new in ('130000 0', '130000 1'):
            text = CAPTURE.replace('130000 1\nS 2 403000', new+'\nS 2 403000')
            if new.endswith('1'):
                text = text.replace('203000 8', '151000 8')
            a, _ = run(text)['rows']
            self.assertEqual(a['eligible_pairs'], 2)
            self.assertEqual(a['gap_ns'], 320000)
        a, b = run(CAPTURE.replace('610000 430000', '701000 430000'))['rows']
        self.assertEqual(a['eligible_pairs'], 3)
        self.assertEqual(b['eligible_pairs'], 0)

    def test_inconsistent(self):
        for old, new in [('6 1 0 0', '6 1 1 0'), ('6 1 0 0', '6 2 0 0'), ('6 1 0 0', '6 1 0 1'),
                         ('B 2', 'B 3'), ('520000', '900000'), ('S 3', 'S 2'), ('2 3 91', '2 3 0'),
                         ('130000 1', '10000 1'), ('S 2 104000', 'S 2 99000'), ('2 '+UUID, '1 '+UUID)]:
            with self.subTest(old=old), self.assertRaises(ValueError):
                run(CAPTURE.replace(old, new))
        for old, new in [(UUID, 'b'*32), ('8 12', '4 12'), ('8 12', '9 12'), ('mixed', 'ignored')]:
            with self.subTest(old=old), self.assertRaises(ValueError):
                run(classes=CLASSES.replace(old, new))
        with self.assertRaises(ValueError):
            run(CAPTURE+'unexpected\n')


if __name__ == '__main__':
    unittest.main()
