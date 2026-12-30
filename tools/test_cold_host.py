"""Synthetic host gates. Run with python3 -B tools/test_cold_host.py."""
import subprocess
import sys
import threading
import unittest
from unittest.mock import patch

import cold_host as host


def conditions(**changes):
    return dict(load1=3, pressure=1, ac=True, low_power=0, other_live_workers=0,
                swapin=100, swapout=0, file_backed=200) | changes


class ColdHostTest(unittest.TestCase):
    def setUp(self):
        def mock(name, **options):
            manager = patch.object(host, name, **options)
            self.addCleanup(manager.stop)
            return manager.start()

        self.observed = threading.Event()

        def processes():
            if threading.current_thread() is threading.main_thread():
                return 0, 0
            self.observed.set()
            return 3, 64000

        self.machine = mock('hardware', return_value=host.POLICY.copy())
        self.tree = mock('_tree', side_effect=processes)
        self.snapshots = mock('_conditions', side_effect=[conditions(), conditions(file_backed=300)])
        self.pressure = mock('_pressure', return_value=1)
        self.cpu = mock('_cpu', side_effect=[(0, 0, (0, 0, 0, 0)),
                                             (10**9, 2 * 10**9, (200, 100, 900, 0))])

    def run_trial(self):
        with host.monitor() as report:
            self.assertTrue(self.observed.wait(5))
        return report

    def test_aggregates(self):
        report = self.run_trial()
        self.assertEqual(report['cpu_ns'], 2 * 10**9)
        self.assertEqual(report['background_cores'], 1)
        self.assertEqual(report['peak_processes'], 3)
        self.assertEqual(report['peak_footprint_bytes'], 64000)
        self.assertEqual(report['peak_pressure'], 1)
        self.assertEqual(report['swapin_bytes'], 0)
        self.assertEqual(report['swapout_bytes'], 0)
        self.assertEqual(report['os_cache']['after_file_backed_bytes'], 300)
        self.assertEqual(report['contamination'], [])

    def test_reject_before_work(self):
        self.machine.return_value['cores'] = 11
        self.snapshots.side_effect = [conditions(ac=False, pressure=2, load1=12, other_live_workers=1)]
        with self.assertRaises(host.Contaminated) as caught:
            with host.monitor():
                self.fail('started despite failed preflight')
        self.assertCountEqual(caught.exception.report['contamination'],
                              ['hardware', 'power', 'pressure', 'load', 'other_live_workers'])

    def test_pressure_spike_and_swap(self):
        self.pressure.return_value = 2
        self.snapshots.side_effect = [conditions(), conditions(swapout=16384, swapin=32 << 20)]
        with self.assertRaises(host.Contaminated) as caught:
            self.run_trial()
        report = caught.exception.report
        self.assertEqual(report['peak_pressure'], 2)
        self.assertEqual(report['swapout_bytes'], 16384)
        self.assertCountEqual(report['contamination'], ['pressure', 'swapin', 'swapout'])

    def test_load_and_power_after(self):
        self.cpu.side_effect = [(0, 0, (0, 0, 0, 0)), (10**9, 10**9, (1100, 100, 0, 0))]
        self.snapshots.side_effect = [conditions(), conditions(low_power=1)]
        with self.assertRaises(host.Contaminated) as caught:
            self.run_trial()
        self.assertCountEqual(caught.exception.report['contamination'], ['power', 'background_load'])

    def test_missing_samples(self):
        self.tree.side_effect = None
        self.tree.return_value = 0, 0
        with self.assertRaises(host.Contaminated) as caught:
            with host.monitor():
                pass
        self.assertIn('no_process_observed', caught.exception.report['contamination'])

    def test_sampler_failure(self):
        def fail():
            self.observed.set()
            raise OSError()

        self.pressure.side_effect = fail
        with self.assertRaises(host.Contaminated) as caught:
            self.run_trial()
        self.assertIn('sample_unavailable', caught.exception.report['contamination'])

    def test_helper_error_retained(self):
        self.snapshots.side_effect = [conditions(), OSError()]
        with self.assertRaisesRegex(ValueError, 'helper failed'):
            with host.monitor() as report:
                raise ValueError('helper failed')
        self.assertIn('postflight_unavailable', report['contamination'])


@unittest.skipUnless(sys.platform == 'darwin', 'uses macOS process counters')
class MacTreeTest(unittest.TestCase):
    def test_includes_grandchildren(self):
        # Block both children on a pipe until the tree has been sampled.
        script = ('import subprocess,sys\n'
                  'with subprocess.Popen([sys.executable,"-c","input()"]) as child:\n'
                  '    print("ready",flush=True)')
        with subprocess.Popen([sys.executable, '-B', '-c', script], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as child:
            try:
                self.assertEqual(child.stdout.readline(), b'ready\n')
                count, footprint = host._tree()
                self.assertGreaterEqual(count, 2)
                self.assertGreater(footprint, 0)
            finally:
                child.communicate(b'\n', timeout=10)


if __name__ == '__main__':
    unittest.main()
