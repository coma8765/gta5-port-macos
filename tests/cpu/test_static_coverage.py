"""Offline coverage checks using synthetic, independently relocated inputs."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
sys.path.insert(0, str(TOOLS))
from static_coverage import compare


REF, STATIC = 0x12345000, 0x76543000
IMAGE = dict(sha256='ab' * 32, size=256)
STAGES = ('discovered', 'lowered', 'emitted', 'runtime_reachable')


class CoverageTest(unittest.TestCase):
    def setUp(self):
        self.ref = dict(IMAGE, base=REF, first=11, last=20, instructions=[[REF, 7]])
        self.inv = dict(IMAGE, base=STATIC, **{stage: [STATIC] for stage in STAGES})

    def test_exact_relocated_and_unavailable_calls(self):
        result = compare(self.ref, self.inv)
        self.assertEqual((result['first'], result['last']), (11, 20))
        self.assertIsNone(result['functions'])
        self.assertIsNone(compare(dict(self.ref, functions=[]), self.inv)['functions'])
        metric = result['instructions']
        self.assertEqual(metric['missing'], {})
        for stage in STAGES:
            row = metric['stages'][stage]
            self.assertEqual((row['covered_sites'], row['covered_weight'], row['percent']), (1, 7, 100))

    def test_independent_weights_and_first_missing_stage(self):
        self.ref['instructions'] = [[REF + i, n] for i, n in enumerate((40, 30, 16, 9, 5))]
        self.ref['functions'] = [[REF, 1], [REF + 4, 9]]
        for i, stage in enumerate(STAGES):
            self.inv[stage] = list(range(STATIC, STATIC + 4 - i))
        result = compare(self.ref, self.inv)
        visits = result['instructions']
        self.assertEqual(visits['missing'], dict(zip(STAGES, (5, 9, 16, 30))))
        for stage, weight in zip(STAGES, (95, 86, 70, 40)):
            self.assertEqual(visits['stages'][stage]['covered_weight'], weight)
        calls = result['functions']
        self.assertEqual(calls['hot_weight'], 10)
        self.assertEqual(calls['stages']['runtime_reachable']['percent'], 10)
        self.assertEqual(calls['missing'], {'discovered': 9})

    def test_duplicates_before_cut_ties_and_exclusions(self):
        self.ref['instructions'] = [[REF + 2, 1], [REF, 48], [REF + 1, 1], [REF, 50],
                                    [REF - 1, 30], [REF + IMAGE['size'], 70]]
        for stage in STAGES:
            self.inv[stage] = [STATIC, STATIC + 1, STATIC]
        metric = compare(self.ref, self.inv)['instructions']
        self.assertEqual((metric['weight'], metric['excluded_weight']), (100, 100))
        self.assertEqual((metric['hot_sites'], metric['hot_weight']), (2, 99))
        runtime = metric['stages']['runtime_reachable']
        self.assertEqual((runtime['covered_sites'], runtime['percent']), (2, 100))

    def test_unknown_runtime_is_distinct_from_empty(self):
        self.inv.pop('runtime_reachable')
        metric = compare(self.ref, self.inv)['instructions']
        self.assertIsNone(metric['stages']['runtime_reachable'])
        self.assertEqual(metric['missing'], {'unknown': 7})
        self.inv['runtime_reachable'] = []
        self.assertEqual(compare(self.ref, self.inv)['instructions']['missing'], {'runtime_reachable': 7})

    def test_invalid_input(self):
        for change in (dict(sha256='cd' * 32), dict(size=255), dict(first=21),
                       dict(instructions=[]), dict(instructions=[[REF]]),
                       dict(instructions=[[REF, -1]]), dict(functions=[[REF, None]]),
                       dict(functions=[[REF, True]])):
            with self.subTest(change=change), self.assertRaises(ValueError):
                compare(dict(self.ref, **change), self.inv)
        with self.assertRaises(ValueError):
            compare(self.ref, dict(self.inv, lowered=[]))

    def test_cli_aggregate_only_even_on_error(self):
        with tempfile.TemporaryDirectory() as folder:
            ref, inv = (Path(folder) / name for name in ('reference.json', 'inventory.json'))
            inv.write_text(json.dumps(self.inv))
            for valid in (True, False):
                ref.write_text(json.dumps(self.ref) if valid else 'private-input')
                run = subprocess.run([sys.executable, '-B', TOOLS / 'static_coverage.py', ref, inv],
                                     capture_output=True, text=True)
                self.assertEqual(run.returncode == 0, valid)
                if valid:
                    self.assertEqual(json.loads(run.stdout), compare(self.ref, self.inv))
                for value in (str(REF), str(STATIC), hex(REF), hex(STATIC), IMAGE['sha256'],
                              folder, 'private-input', 'Traceback'):
                    self.assertNotIn(value, run.stdout + run.stderr)


if __name__ == '__main__':
    unittest.main()
