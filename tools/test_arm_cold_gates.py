import json
import unittest

from arm_cold_gates import assess
from arm_cold_report import summary


def launch():
    def dispatch(frame):
        return dict(checked_calls=1, invocations=100, call_violations=0, worst_frame=frame,
                    worst_call_pct=100/101, guest=120, fex_retired=0, cold_native=120)

    def clocks(limit):
        return dict(mean_ms=5, median_ms=5, p95_ms=7, max_ms=limit, violations=0)

    return dict(retired=1940, cold_returns=1940, complete=True, captures=15, parity=True,
                matching_files=True, matching_guest=True, first_frame_difference=None,
                timing_verified=True, frame_lag=1, gameplay_frames=119, trace_complete=True,
                startup=dispatch(1), session=dispatch(1), gameplay=dispatch(1822),
                native_to_first_flip_ms=69, checked_first_return_ms=50,
                native_largest_later_ms=16, checked_largest_later_ms=15,
                cpu_upper=clocks(10), host=clocks(16))


WARM = ['ARM_RECIPE phase=load status=hit reads=1 writes=0 records=2 metadata_bytes=144 elapsed_ns=9 evicted=0',
        'ARM_RECIPE_SESSION reads=1 writes=0 offered=2 hinted=1 prepare_ns=19']


class Gates(unittest.TestCase):
    def test_reducer_keeps_counts_when_span_buffer_fills(self):
        rows = ['ARM_COLD_SESSION 1 3 3000 1', 'ARM_COLD_SPAN image 2 2']
        for i in range(1, 1941):
            rows += [f'ARM_COLD frame={i} charges={i*200} checked={i}',
                     f'ARM_COLD_LINKS frame={i} invocations={i*100}',
                     f'FEX_FRAME {i} {i*201}', f'ARM_CHECKED_CHARGES {i} {i}',
                     f'FEX_COMPILE {i} 1 {i}', 'RT_FRAME ' + json.dumps(dict(retire_ns=i+3))]
        result = assess(summary(rows))
        self.assertEqual(result['gates']['preparation'], 'incomplete')
        self.assertEqual(result['gates']['first_touch'], 'incomplete')
        self.assertEqual(result['observed']['dispatch_gameplay']['passing'], 119)
        self.assertEqual(result['observed']['dispatch_gameplay']['fex_retired'], 119)

    def test_absent_and_partial(self):
        for report in [summary([]), dict(launch(), retired=12, cold_returns=12, parity=False)]:
            result = assess(report)
            self.assertEqual(result['status'], 'incomplete')
            for key in ('replay', 'dispatch_gameplay', 'cpu_upper', 'machine_code_reused'):
                self.assertEqual(result['gates'][key], 'incomplete')

    def test_independent_clocks_and_exact_limits(self):
        report = launch()
        result = assess(report)
        self.assertEqual(result['status'], 'incomplete')
        for key in ('preparation', 'compilation_stalls', 'mapping_cpu', 'ordinary_validation'):
            self.assertEqual(result['gates'][key], 'incomplete')
        for key in ('cpu_upper', 'host', 'lag_one_and_drain', 'dispatch_gameplay'):
            self.assertEqual(result['gates'][key], 'pass')
        report.update(native_to_first_flip_ms=70, checked_largest_later_ms=16.000001)
        report['cpu_upper'].update(max_ms=10.000001, violations=1)
        report['host'].update(max_ms=16.001, violations=1)
        result = assess(report)
        for key in ('preparation', 'compilation_stalls', 'cpu_upper', 'host'):
            self.assertEqual(result['gates'][key], 'fail')
        self.assertEqual(result['observed']['host']['passing'], 118)

    def test_coverage_does_not_hide_dispatch(self):
        report = launch()
        report['startup'].update(invocations=99, worst_call_pct=1, call_violations=1)
        report['session'].update(worst_call_pct=1, call_violations=1)
        report['gameplay'].update(worst_frame=1940, worst_call_pct=1.1, call_violations=1)
        result = assess(report)
        for key in ('dispatch_startup', 'dispatch_gameplay', 'dispatch_session'):
            self.assertEqual(result['gates'][key], 'fail')
        self.assertEqual(result['observed']['dispatch_gameplay']['passing'], 118)

    def test_divergent_or_missing_clock(self):
        gates = assess(dict(launch(), parity=False, matching_guest=False, timing_verified=False))['gates']
        self.assertEqual(gates['replay'], 'fail')
        self.assertEqual(gates['cpu_upper'], 'incomplete')
        self.assertEqual(assess(dict(launch(), frame_lag=0))['gates']['lag_one_and_drain'], 'fail')
        self.assertEqual(assess(dict(launch(), captures=14))['gates']['checkpoints'], 'fail')

    def test_metadata_is_never_machine_code(self):
        result = assess(launch(), ['private addresses'] + WARM)
        self.assertEqual(result['gates']['recipe_used'], 'pass')
        self.assertEqual(result['gates']['machine_code_reused'], 'fail')
        self.assertNotIn('private', json.dumps(result))
        self.assertEqual(assess(launch(), WARM[:1])['gates']['recipe_used'], 'incomplete')
        for bad in [WARM * 2, [WARM[0], WARM[1].replace('hinted=1', 'hinted=3')]]:
            with self.assertRaises(ValueError):
                assess(launch(), bad)

    def test_invalid_measurements(self):
        for bad in [dict(max_ms=11), dict(violations=-1), dict(mean_ms=float('nan'))]:
            report = launch()
            report['cpu_upper'].update(bad)
            with self.assertRaises(ValueError):
                assess(report)


if __name__ == '__main__':
    unittest.main()
