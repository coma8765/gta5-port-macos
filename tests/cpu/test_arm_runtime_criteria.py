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


def diagnostic(last_entries=298):
    # One empty checked call at startup. Frame two includes a reference
    # fallback and a service-only dispatch. On frame three only the second
    # retry progresses, hiding two empty calls from a retirement bound alone.
    rows = log(((100, 1), (200, 0), (last_entries, 3)))
    for i, row in enumerate(rows):
        fields = row.split()
        if fields[0] == 'ARM_NATIVE':
            fields[8] = '4' if fields[1] == '3' else '0'
            if fields[1] == '3':
                fields[4] = fields[5] = str(int(fields[4]) + 20_000)
        elif fields[0] == 'FEX_FRAME':
            fields[20] = str(int(fields[1] != '1'))
            if fields[1] == '3':
                fields[2] = fields[3] = str(int(fields[2]) + 20_001)
        rows[i] = ' '.join(fields)
    rows.extend([
        'ARM_DISPATCH 1 0 0 0 0 1 100 1 0 1 0',
        'ARM_DISPATCH_TRACE 1 D' + 'A'*100 + 'Z',
        'ARM_DISPATCH 2 0 0 0 0 3 200 0 0 0 1',
        'ARM_DISPATCH_TRACE 2 D' + 'A'*200 + 'DUD',
        f'ARM_DISPATCH 3 10000 5000 3000 10 1 {last_entries} 3 2 2 0',
        'ARM_DISPATCH_TRACE 3 D' + 'A'*last_entries + 'ZER',
    ])
    return rows


def owned(last_entries=400):
    # One owner fallback in frame 1. Frame 2 used only the adapter.
    # In frame 3, the adapter's first call and both owner retries are
    # checked attempts, but only the owner's Z starts a fallback request.
    rows = log(((100, 1), (200, 0), (last_entries, 4)))
    n = 300 + last_entries
    rows = replace(rows, 'ARM_NATIVE 3 ', f'ARM_NATIVE 3 {n} {n} {n} {n} 1 0 3 0')
    return rows + [
        'ARM_OWNER 1 1 0 1',
        'ARM_OWNER 2 1 1 1',
        'ARM_OWNER 3 2 2 2',
        'ARM_DISPATCH 1 0 0 0 0 0 100 1 0 0 0',
        'ARM_DISPATCH_TRACE 1 O' + 'A'*100 + 'F',
        'ARM_DISPATCH 2 0 0 0 0 1 200 0 0 0 0',
        'ARM_DISPATCH_TRACE 2 D' + 'A'*200,
        f'ARM_DISPATCH 3 0 0 0 0 1 {last_entries} 4 2 2 0',
        'ARM_DISPATCH_TRACE 3 DFO' + 'A'*last_entries + 'ZER',
    ]


class CriteriaTests(unittest.TestCase):
    def test_precompiled_share(self):
        sample = ['CPU_BACKEND native-arm64', 'ARM_NATIVE 0 10 10 98 12 1 0 1 100',
                  'ARM_OWNER 0 1 0 1', 'FEX_FRAME 0 100 99 1' + ' 0'*25]
        report = criteria.coverage(sample + sample)
        self.assertEqual(report['status'], 'pass')
        self.assertEqual((report['other'], report['precompiled_pct']), (1, 98))
        self.assertEqual(criteria.coverage(sample + sample[1:])['status'], 'unverified')
        self.assertEqual(criteria.coverage(sample[:-1])['status'], 'unverified')
        sample[1] = sample[1].replace(' 98 ', ' 97 ')
        self.assertEqual(criteria.coverage(sample)['status'], 'fail')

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

    def test_dispatch_trace_counts_all_attempts_without_edges(self):
        report = criteria.assess(diagnostic(), 2, 3, require_dispatch=True)
        self.assertEqual(report['status'], 'pass')
        self.assertEqual(report['dispatch'], dict(frames=3, local=10000, tails=5000,
                         lookup_hits=3000, lookup_misses=10, outer=5, entries=598,
                         checked=4, retries=2, empty=3, reference=1))
        self.assertEqual(report['all_frames']['fex_zero_retirement_min'], 1)
        self.assertEqual(report['window']['fex_zero_retirement_min'], 0)
        self.assertEqual(report['window']['fex_retired'], 4)
        self.assertEqual(report['window']['generated_charges'], 20498)
        self.assertEqual(report['window']['worst_dispatches'], 301)
        self.assertEqual(report['window']['worst_calls'], 3)
        boundary = criteria.assess(diagnostic(297), 2, 3)
        self.assertEqual(boundary['status'], 'fail')
        self.assertEqual(boundary['all_frames']['worst_pct'], 1)
        self.assertEqual(boundary['all_frames']['worst_frame'], 3)

    def test_owner_and_adapter_are_not_productive_entries(self):
        report = criteria.assess(owned(), 2, 3, require_dispatch=True)
        self.assertEqual(report['status'], 'pass')
        self.assertEqual(report['ownership'], dict(runs=2, adapter=2, requests=2))
        self.assertEqual(report['dispatch']['outer'], 2)
        self.assertEqual(report['dispatch']['checked'], 5)
        self.assertEqual(report['dispatch']['retries'], 2)
        self.assertEqual(report['window']['worst_dispatches'], 404)
        boundary = criteria.assess(owned(396), 2, 3, require_dispatch=True)
        self.assertEqual(boundary['status'], 'fail')
        self.assertEqual(boundary['window']['worst_pct'], 1)
        self.assertEqual(criteria.trace_counts('1', 'DAZER'), (1, 1, 1, 3, 2, 2, 0))

    def test_normal_owner_build_without_dispatch_events(self):
        rows = without(owned(), 'ARM_DISPATCH')
        report = criteria.assess(rows, 2, 3)
        self.assertEqual(report['status'], 'pass')
        self.assertEqual(report['ownership'], dict(runs=2, adapter=2, requests=2))
        self.assertNotIn('dispatch', report)
        self.assertEqual(criteria.assess(rows, 2, 3, require_dispatch=True)['status'], 'unverified')
        for bad in (without(rows, 'ARM_OWNER 2 '), rows+['ARM_OWNER 3 2 2 2'],
                    replace(rows, 'ARM_OWNER 2 ', 'ARM_OWNER 2 0 1 1'),
                    replace(rows, 'ARM_OWNER 3 ', 'ARM_OWNER 3 2 0 2'),
                    replace(rows, 'ARM_OWNER 3 ', 'ARM_OWNER 3 2 2 0'),
                    replace(rows, 'ARM_OWNER 1 ', 'ARM_OWNER 1 1 0 2')):
            self.assertEqual(criteria.assess(bad, 2, 3)['status'], 'unverified')

    def test_owner_trace_must_match_each_counter_per_frame(self):
        rows = owned()
        for bad in (without(rows, 'ARM_OWNER'), without(rows, 'ARM_OWNER 1 '),
                    replace(rows, 'ARM_OWNER 2 ', 'ARM_OWNER 2 2 1 1'),
                    replace(rows, 'ARM_OWNER 3 ', 'ARM_OWNER 3 2 3 2'),
                    replace(rows, 'ARM_OWNER 3 ', 'ARM_OWNER 3 2 2 3'),
                    replace(rows, 'ARM_DISPATCH 3 ', 'ARM_DISPATCH 3 0 0 0 0 2 400 4 2 2 0'),
                    rows[:-1]+[rows[-1].replace('DFO', 'DOF')],
                    rows[:-1]+[rows[-1].replace('DFO', 'DFOO')],
                    rows[:-1]+[rows[-1].replace('DFO', 'DFOE').replace('ZER', 'ZR')]):
            self.assertEqual(criteria.assess(bad, 2, 3)['status'], 'unverified')

    def test_owner_returns_after_one_checked_instruction(self):
        rows = replace(owned(), 'ARM_OWNER 3 ', 'ARM_OWNER 3 2 1 4')
        rows = replace(rows, 'ARM_DISPATCH 3 ', 'ARM_DISPATCH 3 0 0 0 0 0 400 4 1 2 0')
        rows = replace(rows, 'ARM_DISPATCH_TRACE 3 ', 'ARM_DISPATCH_TRACE 3 OF' + 'A'*400 + 'ZZR')
        self.assertEqual(criteria.assess(rows, 2, 3)['status'], 'pass')
        # Three requests, but only F and R retired. Three retirements would
        # fit the counter bound while violating the independent event trace.
        extra = replace(rows, 'ARM_NATIVE 3 ', 'ARM_NATIVE 3 700 700 700 700 1 0 4 0')
        self.assertEqual(criteria.assess(extra, 2, 3)['status'], 'unverified')
        self.assertEqual(criteria.assess(without(extra, 'ARM_DISPATCH'), 2, 3)['status'], 'pass')
        excess = replace(extra, 'ARM_NATIVE 3 ', 'ARM_NATIVE 3 700 700 700 700 1 0 5 0')
        self.assertEqual(criteria.assess(without(excess, 'ARM_DISPATCH'), 2, 3)['status'], 'unverified')

    def test_incomplete_or_inconsistent_dispatch(self):
        rows = diagnostic()
        self.assertEqual(criteria.assess(log(), 2, 3, require_dispatch=True)['status'], 'unverified')
        for tag in ('ARM_DISPATCH ', 'ARM_DISPATCH_TRACE '):
            for bad in (without(rows, tag), without(rows, tag+'1 '), rows+[tag+'3 0']):
                self.assertEqual(criteria.assess(bad, 2, 3)['status'], 'unverified')
        for bad in (rows[:-1] + [rows[-1].replace('ZER', replacement)]
                    for replacement in ('', 'EZR', 'ZEF', 'ZRR', 'ZEX', 'ZER extra')):
            self.assertEqual(criteria.assess(bad, 2, 3)['status'], 'unverified')
        # Move a reference or an ARM entry across frames without changing
        # the totals. Also reject impossible zero-retirement evidence.
        no_reference = next(r for r in log() if r.startswith('FEX_FRAME 2 '))
        for bad in (replace(rows, 'FEX_FRAME 2 ', no_reference),
                    replace(rows, 'ARM_NATIVE 1 ', 'ARM_NATIVE 1 99 99 100 100 1 0 0 0'),
                    replace(rows, 'ARM_NATIVE 3 ', 'ARM_NATIVE 3 598 598 20598 20598 1 0 0 0'),
                    replace(rows, 'ARM_DISPATCH 2 ', 'ARM_DISPATCH 2 0 0 0 0 2 200 0 0 0 1')):
            self.assertEqual(criteria.assess(bad, 2, 3)['status'], 'unverified')

    def test_service_only_is_not_a_fallback(self):
        for calls, events, expected in ((0, 'D', 'unverified'), (1, 'DF', 'fail')):
            rows = log(((0, calls),), (40_000_000,))
            rows += [f'ARM_DISPATCH 1 0 0 0 0 1 0 {calls} 0 0 0',
                     f'ARM_DISPATCH_TRACE 1 {events}']
            result = criteria.assess(rows, 1, 1, require_dispatch=True)
            self.assertEqual(result['status'], expected)
            if calls:
                self.assertEqual(result['all_frames']['worst_pct'], 100)
            else:
                self.assertEqual(result['reason'], 'zero dispatch denominator')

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
            for code, rows, flags in ((0, log(), []), (1, log(compile_ns=(60_000_000, 0, 0)), []),
                                      (2, [], []), (0, diagnostic(), ['--require-dispatch']),
                                      (2, log(), ['--require-dispatch'])):
                path.write_text('\n'.join(rows))
                output = StringIO()
                with redirect_stdout(output):
                    actual = criteria.main([str(path), '--first', '2', '--last', '3', *flags])
                self.assertEqual(actual, code)
                self.assertEqual(json.loads(output.getvalue())['status'], ('pass', 'fail', 'unverified')[code])
                self.assertNotIn('private-name', output.getvalue())
                self.assertNotIn('feedface', output.getvalue())
                self.assertNotIn('AAAA', output.getvalue())


if __name__ == '__main__':
    unittest.main()
