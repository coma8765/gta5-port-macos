"""Synthetic scheduling checks for the static worker."""
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_prebuild as prebuild


MIB = 1 << 20
GIB = 1 << 30


def full_batches(sizes, cpus, available):
    batches = []
    start = 0
    while start < len(sizes):
        batch = prebuild.next_batch(sizes, cpus, available, start, [])
        batches.append(list(batch))
        start = batch.stop
    return batches


class CompileSchedule(unittest.TestCase):
    def test_incremental_admission(self):
        sizes = [MIB, MIB, MIB, 160 * MIB]
        self.assertEqual(list(prebuild.next_batch(sizes, 2, 8 * GIB, 2, [0])), [2])
        self.assertFalse(prebuild.next_batch(sizes, 2, 8 * GIB, 3, [0]))
        self.assertEqual(list(prebuild.next_batch(sizes, 2, 8 * GIB, 3, [])), [3])

    def test_large_and_mixed(self):
        plan = full_batches
        self.assertEqual(plan([160 * MIB] * 3, 8, 8 * GIB), [[0], [1], [2]])
        self.assertEqual(plan([MIB, MIB, 160 * MIB, MIB, MIB], 8, 8 * GIB),
                         [[0, 1], [2], [3, 4]])
        self.assertEqual(plan([16 * MIB] * 3, 8, 4 * GIB), [[0, 1], [2]])

    def test_small_and_cpu_cap(self):
        plan = full_batches
        self.assertEqual(plan([MIB] * 3, 8, 8 * GIB), [[0, 1, 2]])
        self.assertEqual(plan([MIB] * 3, 2, 8 * GIB), [[0, 1], [2]])
        self.assertEqual(plan([MIB] * 3, 8, 0), [[0], [1], [2]])

    @patch.object(subprocess, 'check_output')
    def test_capacity(self, probe):
        probe.return_value = ('Mach Virtual Memory Statistics: (page size of 16384 bytes)\n'
                              'Pages free: 10.\nPages inactive: 20.\nPages active: 40.')
        self.assertEqual(prebuild.available_memory(), 30 * 16384)
        probe.return_value = 'unknown'
        self.assertEqual(prebuild.available_memory(), 0)
        probe.side_effect = subprocess.TimeoutExpired('vm_stat', 2)
        self.assertEqual(prebuild.available_memory(), 0)

    @patch.object(prebuild, 'available_memory', return_value=4 * GIB)
    @patch.object(prebuild.os, 'cpu_count', return_value=8)
    def test_shared_cost_order_and_failure(self, cpu, memory):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            headers = [root / name for name in ('program.hpp', 'image0.hpp', 'image1.hpp')]
            for header in headers:
                header.touch()
            with (root / 'shared.hpp').open('wb') as shared:
                shared.truncate(20 * MIB)
            result = {}
            self.assertEqual(prebuild.compile_headers(headers, headers.index, result), [0, 1, 2])
            self.assertEqual(result['compile_batches'], [1, 1, 1])
            self.assertEqual(result['compile_workers'], 1)
            memory.return_value = 8 * GIB
            self.assertEqual(prebuild.compile_headers(headers, headers.index, result), [0, 1, 2])
            self.assertEqual(result['compile_batches'], [3])
            memory.return_value = 0
            calls = []

            def fail(path):
                calls.append(path)
                raise prebuild.Failure('static_compile_failed')

            with self.assertRaisesRegex(prebuild.Failure, 'static_compile_failed'):
                prebuild.compile_headers(headers, fail, {})
            self.assertEqual(calls, headers[:1])


if __name__ == '__main__':
    unittest.main()
