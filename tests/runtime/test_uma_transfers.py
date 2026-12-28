"""Synthetic Metal transfers, including two publications in the last return."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import uma_transfers as uma
from test_outer_clock import sample, lines


def trace():
    previous = None
    for seq in range(1, 4):
        f, gpu, clock = sample(seq, 1, seq < 3, previous)
        previous = f
        f.update(cpu_timing='upper_only', fast_service_returns=1)
        del f['unicorn_us']
        extra = clock['publications'] * 9000
        clock['publication_ns'] += extra
        clock.update(checked=2, runtime_ns=clock['engine_ns'] + clock['dispatch_ns'] + clock['other_ns'] - extra)
        yield 'ARM_UPPER ' + ' '.join(f'{k}={clock[k]}' for k in uma.outer.UPPER_FIELDS)
        yield from lines((f, gpu))
        yield f'UMA_CAPTURE\t{seq}\tcommands\t4\t1024\t16\t64\t{int(seq > 1)}'
        yield f'UMA_PLAN\t{seq}\t' + ('0\t0\tempty', '1\t4\tnew', '1\t4\trepeat')[seq-1]
        yield f'uma_metal\t1\t{seq}\t4096\tflip\tgpu_tile\t256\t0\t256\t256\t8\t8\t32\t1'
        done = f['gpu_complete_ns']
        yield f'uma_metal_time\t1\t{seq}\t{done-60000}\t{done}\t49\t{done+10}\t{done+20}\t0'
        retired = f['retire_ns']
        stamps = [f['join_ns']] + [retired + n for n in (-6000, -5000, -2000, -500, 0, 100)]
        yield f'uma_publish\t1\t{seq}\t{min(3, seq+1)}\t256\t8\t' + '\t'.join(map(str, stamps))


class Transfers(unittest.TestCase):
    def test_double_drain(self):
        report = uma.measure(trace(), 3, 3)
        self.assertEqual(report['metal']['flip/gpu_tile']['guest_bytes'], 512)
        self.assertEqual(report['labels_bytes'], 16)
        self.assertEqual(report['capture']['commands']['unchanged_bytes'], 64)
        row, = report['timeline']
        self.assertEqual([e['sequence'] for e in row['events']], [2, 3])
        self.assertEqual(row['movement_ns'], 6000)
        self.assertEqual(row['unclassified_ns'], 10800)
        self.assertEqual(uma.measure(trace(), 1, 3)['plans'], dict(new=1, repeat=1, empty=1))

    def test_reject_invalid(self):
        data = list(trace())
        for old, new in [('3\t256\t8', '3\t512\t8'), ('3\t256\t8', '2\t256\t8'),
                         ('1095000', '1093000'), ('1\t4\trepeat', '0\t0\trepeat'),
                         ('publications=2', 'publications=1'), ('gpu_tile\t256', 'gpu_tile\t512')]:
            changed = [s.replace(old, new) for s in data]
            self.assertNotEqual(changed, data)
            with self.subTest(old=old), self.assertRaises(ValueError):
                uma.measure(changed, 1, 3)
        for bad in (data[:-1], data + [data[-1]], data + ['UMA_CAPTURE_ERROR']):
            with self.assertRaises(ValueError):
                uma.measure(bad, 1, 3)


if __name__ == '__main__':
    unittest.main()
