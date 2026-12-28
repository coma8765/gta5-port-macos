"""Synthetic diagnostic logs only. No guest images or runtime required."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_runtime_criteria as criteria


def log(steps=((100, 1), (200, 0), (300, 2)), compile_ns=(59_999_999, 16_000_000, 0), width=37):
    rows = ['unrelated output containing 0xfeedface',
            'ARM_WARM regions=1 compile_ns=40000000 bytes=16 wall_ns=50000000']
    entries = calls = elapsed = 0
    for n, ((hits, fex), ns) in enumerate(zip(steps, compile_ns, strict=True), 1):
        entries += hits
        calls += fex
        elapsed += ns
        total = entries + calls
        rows += [f'ARM_DUE {n} 0 1', f'ARM_NATIVE {n} {entries} {entries} {entries} {entries} 1 0 {calls} 0',
                 f'FEX_COMPILE {n} {n} {elapsed} {n*16} 0',
                 f'FEX_FRAME {n} {total} {total} {calls}' + ' 0' * (width-4),
                 f'ARM_DEADLINE {n} 0 2']
    return rows + ['FEX_DEADLINE_500X interval=512000 polls=0 skipped=1']


def replace(rows, prefix, replacement):
    return [replacement if line.startswith(prefix) else line for line in rows]


def without(rows, *prefixes):
    return [line for line in rows if not line.startswith(prefixes)]


class CriteriaTests(unittest.TestCase):
    def test_preparation_is_outside_execution(self):
        def check(reads, matched):
            return criteria.assess([f'ARM_PREPARE_DUE reads={reads} matched={matched}', *log()], 1, 3)
        result = check(7, 1)
        self.assertEqual(result['status'], 'pass')
        self.assertEqual(result['deadlines']['preparation']['reads'], 7)
        self.assertEqual(result['deadlines']['arm_due']['reads'], 0)
        self.assertEqual(check(3, 0)['status'], 'fail')
        self.assertEqual(check(0, 1)['status'], 'unverified')
        self.assertEqual(check(9, 2)['status'], 'unverified')

    def test_retirement_bound_is_per_frame(self):
        rows = log(((1000, 2), (1000, 1), (1000, 4)))
        # The second frame retires five instructions in one FEX call.
        # It cannot cancel zero-retirement calls on either adjacent frame.
        for i, row in enumerate(rows):
            if row.startswith('ARM_NATIVE '):
                fields = row.split()
                fields[8] = str([0, 5, 7][int(fields[1]) - 1])
                rows[i] = ' '.join(fields)
            elif row.startswith('FEX_FRAME '):
                fields = row.split()
                fields[2] = fields[3] = str(1010 * int(fields[1]))
                rows[i] = ' '.join(fields)
        result = criteria.assess(rows, 2, 3)
        self.assertEqual(result['all_frames']['fex_zero_retirement_min'], 4)
        self.assertEqual(result['window']['fex_zero_retirement_min'], 2)
        self.assertEqual(result['window']['fex_retired'], 7)
        self.assertEqual(result['window']['generated_charges'], 2000)
        self.assertEqual(result['window']['total_charges'], 2020)

    def test_all_and_inclusive_window(self):
        for width in (29, 33, 37):
            result = criteria.assess(log(width=width), 2, 3)
            self.assertEqual(result['status'], 'pass')
            self.assertEqual(result['all_frames']['worst_frame'], 1)
            self.assertEqual(result['window']['worst_frame'], 3)
            self.assertEqual(result['window']['arm_entries'], 500)
            self.assertEqual(result['window']['fex_calls'], 2)
            self.assertAlmostEqual(result['window']['fex_pct'], 200/502)
            self.assertEqual(result['deadlines']['arm_deadline']['bypasses'], 6)

    def test_one_frame_only(self):
        result = criteria.assess(log(((1, 0),), (40_000_000,)), 1, 1)
        self.assertEqual(result['status'], 'pass')
        self.assertEqual(result['all_frames'], result['window'])
        self.assertEqual(result['compilation']['later_frames'], 0)
        self.assertIsNone(result['compilation']['later_peak_frame'])

    def test_startup_cannot_hide_behind_window(self):
        result = criteria.assess(log(((99, 1), (1000, 0), (1000, 0))), 2, 3)
        self.assertEqual(result['status'], 'fail')
        self.assertLess(result['all_frames']['fex_pct'], 1)
        self.assertEqual(result['all_frames']['frames_at_or_above_1pct'], 1)
        self.assertEqual(result['all_frames']['worst_pct'], 1)
        self.assertTrue(result['window']['passed'])

    def test_single_bad_delta_and_zero_denominator(self):
        failed = criteria.assess(log(((1000, 0), (0, 1), (1000, 0))), 2, 3)
        self.assertEqual(failed['status'], 'fail')
        self.assertEqual(failed['window']['worst_pct'], 100)
        self.assertEqual(failed['window']['worst_frame'], 2)
        empty = criteria.assess(log(((1000, 0), (0, 0), (1000, 0))), 3, 3)
        self.assertEqual(empty['status'], 'unverified')

    def test_exact_integer_comparison(self):
        calls = 1 << 55
        steps = ((99*calls+2, calls), (99*calls+1, calls), (500, 0))
        result = criteria.assess(log(steps), 1, 3)
        self.assertEqual(result['status'], 'pass')
        self.assertEqual(result['window']['worst_frame'], 2)

    def test_compile_overlap_and_strict_startup(self):
        result = criteria.assess(log(), 1, 3)['compilation']
        self.assertEqual(result['initial_ns'], 69_999_999)
        self.assertTrue(result['passed'])
        self.assertEqual(result['later_peak_ns'], 16_000_000)
        self.assertEqual(result['later_peak_frame'], 2)
        boundary = criteria.assess(log(compile_ns=(60_000_000, 0, 0)), 2, 3)
        self.assertEqual(boundary['status'], 'fail')
        self.assertFalse(boundary['compilation']['initial_under_70ms'])
        late = criteria.assess(log(compile_ns=(50_000_000, 16_000_001, 0)), 3, 3)
        self.assertEqual(late['status'], 'fail')
        self.assertEqual(late['compilation']['later_over_16ms'], 1)

    def test_partial_or_missing_deadline_evidence(self):
        for prefixes in [('ARM_DUE', 'ARM_DEADLINE'), ('ARM_DUE 2',), ('ARM_DEADLINE 3',),
                         ('FEX_DEADLINE_500X',)]:
            result = criteria.assess(without(log(), *prefixes), 2, 3)
            self.assertEqual(result['status'], 'unverified')
            self.assertEqual(result['deadlines']['status'], 'unknown')
            self.assertTrue(result['all_frames']['passed'])
        self.assertIsNone(criteria.assess(without(log(), 'ARM_DUE'), 2, 3)['deadlines']['arm_due'])

    def test_recorded_deadline_reads(self):
        for tag in ('ARM_DUE', 'ARM_DEADLINE'):
            result = criteria.assess(replace(log(), tag+' 1 ', tag+' 1 2 3'), 2, 3)
            self.assertEqual(result['deadlines']['status'], 'fail')
            self.assertEqual(result['status'], 'fail')
        rows = without(log(), 'ARM_DUE', 'ARM_DEADLINE')
        rows[-1] = rows[-1].replace('polls=0', 'polls=1')
        self.assertEqual(criteria.assess(rows, 2, 3)['status'], 'fail')

    def test_missing_duplicate_extra_or_truncated(self):
        rows = log()
        for tag in ('FEX_FRAME', 'FEX_COMPILE', 'ARM_NATIVE'):
            item = next(r for r in rows if r.startswith(tag+' 2 '))
            for bad in (without(rows, tag+' 1 '), without(rows, tag+' 3 '), rows+[item],
                        replace(rows, item, item.rsplit(' ', 1)[0])):
                self.assertEqual(criteria.assess(bad, 2, 3)['status'], 'unverified')
        for first, last in ((0, 3), (3, 2), (1, 2), (1, 4), (True, 3)):
            self.assertEqual(criteria.assess(rows, first, last)['status'], 'unverified')

    def test_bad_accounting_or_unsigned_fields(self):
        rows = log()
        for bad in (without(rows, 'ARM_WARM'), rows+[rows[1]], rows+[rows[-1]],
                    replace(rows, 'ARM_WARM', rows[1]+' bytes=0'),
                    replace(rows, 'ARM_WARM', rows[1].replace('50000000', '39999999')),
                    replace(rows, 'ARM_WARM', rows[1].replace('40000000', '60000000')),
                    replace(rows, 'FEX_COMPILE 2 ', 'FEX_COMPILE 2 2 1 32 0'),
                    replace(rows, 'ARM_NATIVE 3 ', 'ARM_NATIVE 3 2 2 2 2 1 0 3 0'),
                    replace(rows, 'ARM_NATIVE 1 ', 'ARM_NATIVE 1 99 100 100 100 1 0 1 0'),
                    replace(rows, 'ARM_DUE 2 ', 'ARM_DUE 2 0 -1'),
                    replace(rows, 'ARM_DUE 2 ', f'ARM_DUE 2 0 {2**64}'),
                    replace(rows, 'ARM_DUE 2 ', 'ARM_DUE 2 0 0xfeedface')):
            report = criteria.assess(bad, 2, 3)
            self.assertEqual(report['status'], 'unverified')
            self.assertNotIn('feedface', json.dumps(report))

    def test_cli_json_and_exit_codes(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'private-name.log'
            for code, rows in ((0, log()), (1, log(compile_ns=(60_000_000, 0, 0))), (2, [])):
                path.write_text('\n'.join(rows))
                output = StringIO()
                with redirect_stdout(output):
                    actual = criteria.main([str(path), '--first', '2', '--last', '3'])
                self.assertEqual(actual, code)
                self.assertEqual(json.loads(output.getvalue())['status'], ('pass', 'fail', 'unverified')[code])
                self.assertNotIn('private-name', output.getvalue())
                self.assertNotIn('feedface', output.getvalue())


if __name__ == '__main__':
    unittest.main()
