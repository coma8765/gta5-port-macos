"""Synthetic scheduling checks for the static worker."""
from contextlib import ExitStack
from io import StringIO
from pathlib import Path
from types import SimpleNamespace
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


def block(*edges, size=1):
    return [None] * (size - 1) + [(None, None, list(edges), None)]


class LoopSelection(unittest.TestCase):
    def test_repetition_limit_ignores_pc_and_node_order(self):
        code = {}
        for n in range(prebuild.MAX_LOOP_COPIES):
            pc = 100 * (n + 1)
            code[pc] = block(pc + 1, size=2 if n % 2 else 3)
            code[pc + 1] = block(pc, size=3 if n % 2 else 2)
        self.assertEqual(prebuild.compact_heads(code, []), set())
        code.update({1: block(2, size=2), 2: block(1, size=3)})
        repeated = set(code)
        # Same total length, different block lengths.
        code.update({11: block(12), 12: block(11, size=4)})
        for order in (code, dict(reversed(list(code.items())))):
            self.assertEqual(prebuild.compact_heads(order, []), repeated)

    def test_loop_keeps_callee_body_and_return_path(self):
        # Head 1 calls 2 and returns to 5. Both paths have acyclic tails.
        code = {0: block(1), 1: block(2, 5), 2: block(3), 3: block(4), 4: block(),
                5: block(1, 6), 6: block(7), 7: block(99), 8: block(7)}
        self.assertEqual(prebuild.compact_heads(code, []), {0, 8})

    def test_graph_pins_repeated_loops_within_successor_bound(self):
        limit = prebuild.SUCCESSOR_DEPTH
        code = {i: block(i, i + 1) for i in range(1, limit + 6)}
        graph = SimpleNamespace(nodes=[SimpleNamespace(pc=p) for p in (2, 3)])
        self.assertEqual(prebuild.compact_heads(code, [graph]), {1, limit + 4, limit + 5})

    def test_shortest_path_to_shared_tail_wins(self):
        limit = prebuild.SUCCESSOR_DEPTH
        code = {pc: block(pc + 1) for pc in range(1, 2 * limit + 1)}
        code[0] = block(0, 1)
        code[-1] = block(-1, limit)
        for order in (code, dict(reversed(list(code.items())))):
            self.assertEqual(prebuild.compact_heads(order, []), {2 * limit})

    def test_deep_cycle_is_iterative_and_keeps_long_loops(self):
        code = {pc: block(pc + 1) for pc in range(4096)}
        code[4095] = block(0, 4096)
        code.update({4096: block(4097), 4097: block()})
        self.assertEqual(prebuild.compact_heads(code, []), set())


class ImagePlacement(unittest.TestCase):
    def units(self, instructions):
        code = {pc: block(pc + 32, size=min(32, instructions - pc))
                for pc in range(0, instructions, 32)}
        if code:
            code[max(code)][-1][2][:] = [0]
        code[instructions + 64] = block(size=64)  # Shared bodies do not size ordinary units.
        files = ExitStack()
        self.addCleanup(files.close)
        owner = StringIO()
        owner.name = 'program.hpp'
        units = prebuild.ImageUnits(files)
        with patch.object(Path, 'open', side_effect=lambda mode: StringIO()):
            units.start(owner, code, [])
        return units

    def test_instruction_weight_and_compiler_unit_bounds(self):
        size = prebuild.INSTRUCTIONS_PER_UNIT
        for work, count in [(0, 2), (2 * size, 2), (2 * size + 1, 3), (25 * size, 24)]:
            with self.subTest(work=work):
                self.assertEqual(len(self.units(work).parts), count)

    def test_stripes_wrap_independently_of_graphs(self):
        units = self.units(2 * prebuild.INSTRUCTIONS_PER_UNIT + 1)
        for n in range(4):
            units.function(graph=True)
            self.assertIs(units.stream, units.parts[n % 3])
        for n in range(3 * 128 + 1):
            units.function()
            self.assertIs(units.stream, units.parts[(n // 128) % 3])


if __name__ == '__main__':
    unittest.main()
