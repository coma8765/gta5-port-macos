"""Synthetic checks for lagged and synchronous Metal host accounting."""
import contextlib
import io
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_host_time as host


def record(seq=1, lag=0, cross=False, prev=None):
    resume = prev['guest_ret_ns'] if prev else 1000000
    t = max(resume, prev['retire_ns']) if prev else resume
    f = dict(origin='live', backend='metal', status='gpu_completed', clock='monotonic',
             output_reused=False, sequence=seq, frame_lag=lag, cross_frame=cross,
             resume_ns=resume, submit_ns=t + 20000, guest_ret_ns=t + (22000 if cross else 110000),
             join_ns=t + (65000 if cross else 21000), retire_ns=t + 100000,
             gpu_commit_ns=t + 30000, gpu_complete_ns=t + 90000,
             unicorn_us=15, gpu_split=True, prefix_encode_us=10, wait_us=50, gpu_us=49)
    z = dict(sequence=seq, valid=True, join_ns=f['join_ns'], gpu_complete_ns=f['gpu_complete_ns'],
             last_commit_start_ns=t + 40000, last_commit_end_ns=t + 42000,
             wait_begin_ns=t + 42000, uncertainty_ns=2500,
             head_start_ns=t + 31000, head_end_ns=t + 55000, tail_start_ns=t + 48000,
             tail_end_ns=t + 80000, excluded_ns=12500 if cross else 35500)
    return f, z


def lines(*pairs):
    return [tag + ' ' + json.dumps(obj) + '\n' for pair in pairs
            for tag, obj in zip(('RT_FRAME', 'ARM_GPU_SPANS'), pair)]


class HostTime(unittest.TestCase):
    def test_serial_overlap_and_commit(self):
        result = host.measure(lines(record()), 1, 1, True)
        row, = result['rows']
        self.assertEqual(row['cpu_ns'], 15000)
        # The two buffers overlap. Encoding and the final commit stay charged.
        self.assertEqual(row['host_excluded_ns'], 35500)
        self.assertEqual(row['host_ns'], 74500)
        self.assertEqual(row['spacing_ns'], 74500)
        self.assertEqual(result['metrics']['host']['p95_ms'], .0745)

    def test_no_prefix_and_gap(self):
        f, z = record()
        f.update(gpu_split=False, gpu_commit_ns=z['last_commit_start_ns'], prefix_encode_us=0, gpu_us=32)
        z.update(head_start_ns=0, head_end_ns=0, excluded_ns=27000)
        self.assertEqual(host.measure(lines((f, z)), 1, 1, True)['rows'][0]['host_ns'], 83000)
        f, z = record()
        f.update(gpu_us=42)
        z.update(tail_start_ns=z['tail_start_ns'] + 14000, excluded_ns=23500)
        self.assertEqual(host.measure(lines((f, z)), 1, 1, True)['rows'][0]['host_ns'], 86500)

    def test_lagged_return_and_final_drain(self):
        a = record(lag=1, cross=True)
        b = record(2, 1, True, a[0])
        c = record(3, 1, False, b[0])
        log = lines(a, b, c)
        result = host.measure(log, 1, 3, True)
        self.assertEqual(result['deferred'], 2)
        rows = result['rows']
        self.assertEqual([r['host_excluded_ns'] for r in rows], [0, 12500, 48000])
        self.assertEqual([r['spacing_excluded_ns'] for r in rows], [12500, 12500, 35500])
        self.assertEqual([r['host_ns'] for r in rows], [22000, 87500, 140000])
        self.assertEqual([r['spacing_ns'] for r in rows], [87500, 87500, 74500])
        self.assertEqual(host.measure(log, 3, 3, True)['rows'], rows[-1:])
        with self.assertRaises(ValueError):
            host.measure(lines(a, b), 1, 2)

    def test_late_join(self):
        f, z = record()
        f['join_ns'] = z['join_ns'] = f['gpu_complete_ns'] + 100
        z['excluded_ns'] = 0
        self.assertEqual(host.measure(lines((f, z)), 1, 1, True)['rows'][0]['host_ns'], 110000)

    def test_bad_markers_and_sequence(self):
        a, b = lines(record())
        for log in ([], [a], [b], [b, a], [a, a, b], [a, b, b], [a, b, a, b],
                    [a, ' ' + b], [a, 'ARM_GPU_SPANS []'], [a, 'ARM_GPU_SPANS {'],
                    [a, b.replace('{', '{"sequence":1,')], [a, b.replace('true', 'NaN')]):
            with self.subTest(log=log), self.assertRaises(ValueError):
                host.measure(log, 1, 1)
        for first, last in ((0, 1), (2, 1), (1, 2)):
            with self.assertRaises(ValueError):
                host.measure([a, b], first, last)

    def test_stale_or_inconsistent_receipts(self):
        f, z = record()
        for field, value in (('valid', False), ('valid', 1), ('sequence', True), ('sequence', 2),
                             ('join_ns', 0), ('gpu_complete_ns', 0), ('head_start_ns', 3),
                             ('tail_end_ns', z['gpu_complete_ns'] + 5000), ('uncertainty_ns', -1),
                             ('uncertainty_ns', 100000), ('last_commit_end_ns', z['wait_begin_ns'] + 1),
                             ('excluded_ns', 35501), ('tail_start_ns', z['tail_end_ns'])):
            with self.subTest(field=field), self.assertRaises(ValueError):
                host.measure(lines((f, dict(z, **{field: value}))), 1, 1)
        for field, value in (('gpu_split', False), ('frame_lag', True), ('frame_lag', 2),
                             ('cross_frame', True), ('clock', 'wall'), ('output_reused', True),
                             ('wait_us', 100), ('prefix_encode_us', 1), ('gpu_us', 50),
                             ('unicorn_us', 21), ('submit_ns', 0), ('gpu_commit_ns', 0)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                host.measure(lines((dict(f, **{field: value}), z)), 1, 1)

    def test_previous_frame_still_checked(self):
        a = record(lag=1, cross=True)
        f, z = record(2, 1, False, a[0])
        for change in (dict(resume_ns=f['resume_ns']+1), dict(frame_lag=0),
                       dict(submit_ns=a[0]['retire_ns']-1)):
            with self.assertRaises(ValueError):
                host.measure(lines(a, (dict(f, **change), z)), 2, 2)
        a[1]['valid'] = False
        with self.assertRaises(ValueError):
            host.measure(lines(a, (f, z)), 2, 2)

    def test_cli(self):
        out = io.StringIO()
        log = io.StringIO('unrelated\n' + ''.join(lines(record())))
        with patch.object(Path, 'open', return_value=log), contextlib.redirect_stdout(out):
            host.main(['stderr.log', '--last', '1'])
        result = json.loads(out.getvalue())
        self.assertEqual(result['count'], 1)
        self.assertNotIn('rows', result)

    def test_cli_no_partial_result(self):
        out = io.StringIO()
        log = io.StringIO(''.join(lines(record())))
        with patch.object(Path, 'open', return_value=log), contextlib.redirect_stdout(out), \
                contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as err:
            host.main(['stderr.log', '--last', '2', '--rows'])
        self.assertEqual(err.exception.code, 2)
        self.assertEqual(out.getvalue(), '')


if __name__ == '__main__':
    unittest.main()
