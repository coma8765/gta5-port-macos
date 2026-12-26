"""Synthetic native dispatch and synchronous/deferred publication checks."""
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / 'tools'), str(ROOT / 'tests/gpu')]
import arm_outer_clock as outer
from test_arm_host_time import record, lines


def sample(seq=1, lag=0, cross=False, prev=None):
    frame, gpu = record(seq, lag, cross, prev)
    frame['dispatches'] = 5 if seq == 1 else 6
    prior = bool(prev and prev['cross_frame'])
    visits = int(prior) + int(not cross)
    wait = int(prior) * 26000 + int(not cross) * 70000
    prefix = 500 if seq == 1 else 0
    publication = visits * 2000
    other = frame['guest_ret_ns'] - frame['resume_ns'] - prefix - wait - publication - 19000
    clock = dict(frame=seq, valid=1, prefix_ns=prefix, engine_ns=13000, dispatch_ns=1000,
                 handler_ns=2000, capture_ns=3000, publication_ns=publication, wait_ns=wait,
                 other_ns=other, calls=5, quanta=6, retries=1, handlers=2, captures=1,
                 publications=visits, waits=visits)
    return frame, gpu, clock


def log(*samples):
    result = []
    for f, z, c in samples:
        result.append('ARM_OUTER ' + ' '.join(f'{key}={value}' for key, value in c.items()) + '\n')
        result.extend(lines((f, z)))
    return result


class OuterClock(unittest.TestCase):
    def test_draw_snapshot_summary(self):
        frames = log(sample())
        summary = 'ARM_DRAW_SNAPSHOTS deferred=1 shared=1 bytes=42 shared_bytes=42\n'
        self.assertEqual(outer.measure(frames, 1, 1, True),
                         outer.measure(frames + [summary], 1, 1, True))

    def test_serial(self):
        report = outer.measure(log(sample()), 1, 1, True)
        row, = report['rows']
        self.assertEqual(row['cpu_lower_ns'], 14000)
        self.assertEqual(row['cpu_upper_ns'], 33000)
        self.assertEqual(row['cpu_with_handlers_ns'], 35000)
        self.assertEqual(row['wait_host_ns'], 34500)
        self.assertEqual(row['host_ns'], 74500)
        self.assertEqual(report['totals']['retries'], 1)

    def test_deferred_and_double_drain(self):
        a = sample(lag=1, cross=True)
        b = sample(2, 1, True, a[0])
        c = sample(3, 1, False, b[0])
        data = log(a, b, c)
        rows = outer.measure(data, 1, 3, True)['rows']
        self.assertEqual([r['gpu_excluded_ns'] for r in rows], [0, 12500, 48000])
        self.assertEqual([r['wait_host_ns'] for r in rows], [0, 13500, 48000])
        self.assertEqual([r['host_ns'] for r in rows], [22000, 87500, 140000])
        self.assertEqual([r['spacing_ns'] for r in rows], [87500, 87500, 74500])
        self.assertEqual(outer.measure(data, 3, 3, True)['rows'], rows[2:])
        for i, key in ((0, 'publication_ns'), (0, 'wait_ns'), (1, 'prefix_ns')):
            f, z, clock = (a, b, c)[i]
            changed = dict(clock, **{key: 1, 'other_ns': clock['other_ns'] - 1})
            samples = [a, b, c]
            samples[i] = (f, z, changed)
            with self.subTest(key=key), self.assertRaises(ValueError):
                outer.measure(log(*samples), 3, 3)

    def test_bad_receipts(self):
        data = log(sample())
        for bad in (data[1:], data + data[:1], [' ' + data[0]] + data[1:],
                    [data[0].strip() + ' calls=5'] + data[1:]):
            with self.assertRaises(ValueError):
                outer.measure(bad, 1, 1)
        f, z, c = sample()
        for key, value in [('frame', 2), ('valid', 0), ('captures', 2), ('waits', 2),
                           ('handlers', 0), ('other_ns', 1), ('retries', 0), ('quanta', -1)]:
            with self.subTest(key=key), self.assertRaises(ValueError):
                outer.measure(log((f, z, dict(c, **{key: value}))), 1, 1)
        for wait in (68000, 80000):
            changed = dict(c, wait_ns=wait, other_ns=c['other_ns'] + c['wait_ns'] - wait)
            with self.assertRaises(ValueError):
                outer.measure(log((f, z, changed)), 1, 1)
        with self.assertRaises(ValueError):
            outer.measure(log((dict(f, dispatches=6), z, c)), 1, 1)
        with self.assertRaises(ValueError):
            outer.measure(log((f, dict(z, excluded_ns=35501), c)), 1, 1)


if __name__ == '__main__':
    unittest.main()
