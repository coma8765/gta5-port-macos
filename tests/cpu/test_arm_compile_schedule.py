"""Synthetic scheduling checks for the static worker."""
from concurrent.futures import Future
from contextlib import ExitStack
from io import StringIO
from pathlib import Path
from types import SimpleNamespace
import os
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_prebuild as prebuild


MIB = 1 << 20
GIB = 1 << 30


class CompileSchedule(unittest.TestCase):
    def simulate(self, sizes, durations, cpus, available):
        """Finish jobs on a virtual clock so refill checks never depend on thread timing."""
        now = 0
        started = []
        with TemporaryDirectory() as tmp, ExitStack() as stack:
            root = Path(tmp)
            (root / 'shared.hpp').touch()
            headers = [root / f'unit{i}.hpp' for i in range(len(sizes))]
            for path, size in zip(headers, sizes):
                with path.open('wb') as stream:
                    stream.truncate(size * MIB)

            def submit(fn, path):
                i = headers.index(path)
                started.append((now, i))
                future = Future()
                future.end = now + durations[i]
                future.set_result(fn(path))
                return future

            def complete(active, return_when):
                nonlocal now
                self.assertEqual(return_when, prebuild.FIRST_COMPLETED)
                self.assertTrue(active)
                self.assertLessEqual(len(active), cpus)
                if len(active) > 1:
                    self.assertLessEqual(sum((512 + 32 * sizes[i]) * MIB for i in active.values()),
                                         available // 2)
                now = min(f.end for f in active)
                return {f for f in active if f.end == now}, None

            stack.enter_context(patch.object(prebuild.os, 'cpu_count', return_value=cpus))
            stack.enter_context(patch.object(prebuild, 'available_memory', return_value=available))
            stack.enter_context(patch.object(prebuild.ThreadPoolExecutor, 'submit', side_effect=submit))
            stack.enter_context(patch.object(prebuild, 'wait', side_effect=complete))
            result = {}
            times = prebuild.compile_headers(headers, headers.index, result)
            self.assertEqual(times, list(range(len(sizes))))
            self.assertEqual(sorted(i for _, i in started), times)
            self.assertEqual(sum(result['compile_batches']), len(sizes))
        return now, started

    def test_backfill_blocked_unit(self):
        # Two 2048 MiB jobs cannot coexist. A 544 MiB job fits beside either.
        # Stopping at the second large job leaves six idle slot-ticks over 10 ticks.
        end, starts = self.simulate([48, 48, 1, 1], [4, 4, 3, 3], 2, 6 * GIB)
        self.assertEqual(starts, [(0, 0), (0, 2), (3, 3), (4, 1)])
        self.assertEqual(end, 8)

    def test_all_fit_keeps_input_order(self):
        sizes = [1, 8, 2, 6]
        end, starts = self.simulate(sizes, sizes, 4, 8 * GIB)
        self.assertEqual(starts, [(0, i) for i in range(4)])
        self.assertEqual(end, 8)

    def test_balanced_work_does_not_cluster_heavy_jobs(self):
        # Largest-first runs three 4 MiB units together for a 1920 MiB
        # reservation. Header order finishes just as early with a lower peak.
        sizes = [1, 4, 4, 1, 2, 4, 4]
        end, starts = self.simulate(sizes, sizes, 3, 8 * GIB)
        peak = max(sum(512 + 32 * sizes[i] for start, i in starts
                       if start <= tick < start + sizes[i]) for tick in range(end))
        self.assertEqual(peak, 1856)
        self.assertEqual(end, 8)

    def test_memory_only_block_preserves_earlier_eligible_jobs(self):
        sizes = [1, 48, 48, 1]
        _, starts = self.simulate(sizes, [2, 4, 4, 3], 4, 7 * GIB)
        self.assertEqual(starts, [(0, 0), (0, 1), (0, 3), (4, 2)])

    def test_expensive_tail(self):
        # Starting the last job after two waves of cheap work takes 10 ticks.
        end, starts = self.simulate([1] * 6 + [8], [1] * 6 + [8], 3, 8 * GIB)
        self.assertIn((0, 6), starts)
        self.assertEqual(end, 8)

    def test_limits_and_isolated_oversize(self):
        for cpus in (1, 3, os.cpu_count() or 1):
            with self.subTest(cpus=cpus):
                self.simulate([1, 160, 16, 2, 160, 16, 1], [3, 1, 5, 2, 3, 2, 1], cpus, 4 * GIB)
        self.assertEqual(self.simulate([16] * 3, [1] * 3, 3, 4 * GIB),
                         (2, [(0, 0), (0, 1), (1, 2)]))
        self.assertEqual(self.simulate([1, 8, 1], [1, 2, 3], 3, 0),
                         (6, [(0, 0), (1, 1), (3, 2)]))

    @patch.object(prebuild, 'available_memory', return_value=4 * GIB)
    @patch.object(prebuild.os, 'cpu_count', return_value=3)
    def test_combined_owner_and_per_image_headers(self, cpu, memory):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            headers = [root / 'program.hpp']
            headers[0].touch()
            (root / 'shared.hpp').touch()
            for name in ('0', '1'):
                directory = root / name
                directory.mkdir()
                for part in ('program.hpp', 'shared.hpp'):
                    with (directory / part).open('wb') as stream:
                        stream.truncate((16 if part == 'program.hpp' else 8) * MIB)
                headers.append(directory / 'image0.hpp')
                with headers[-1].open('wb') as stream:
                    stream.truncate(9 * MIB)
            # The owner fills the 2 GiB budget. Each image costs 1056 MiB with local declarations.
            result = {}
            self.assertEqual(prebuild.compile_headers(headers, headers.index, result), [0, 1, 2])
            self.assertEqual(result['compile_workers'], 1)
            memory.return_value = 5 * GIB
            self.assertEqual(prebuild.compile_headers(headers, headers.index, result), [0, 1, 2])
            self.assertEqual(result['compile_workers'], 2)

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
        return self.start(code)

    def start(self, code):
        files = ExitStack()
        self.addCleanup(files.close)
        owner = StringIO()
        owner.name = 'program.hpp'
        units = prebuild.ImageUnits(files)
        with patch.object(Path, 'open', side_effect=lambda mode: StringIO()):
            units.start(owner, code, [])
        return units

    def route_cycle(self, sizes, count, *, mixed=False):
        code = {}
        for pc, size in enumerate(sizes):
            code[pc] = block((pc + 1) % len(sizes), size=size)
            if mixed and pc == 63:
                code[-1] = block(size=64)
        units = self.start(code)
        self.assertEqual(units.compact, {-1} if mixed else set())
        self.assertEqual(len(units.parts), count)
        heads = [[] for _ in units.parts]
        graph = 0
        for pc in code:
            if pc in units.compact:
                continue
            if mixed and pc % 73 == 0:
                units.function(graph=True)
                self.assertIs(units.stream, units.parts[graph % count])
                graph += 1
            units.function()
            heads[units.parts.index(units.stream)].append(pc)
        self.assertEqual(sorted(pc for part in heads for pc in part), list(range(len(sizes))))
        for part in heads:
            self.assertEqual(part, sorted(part))
        return heads

    def test_long_stripes_at_each_phase(self):
        for phase in range(4):
            with self.subTest(phase=phase):
                sizes = [64 if (pc // 128) % 4 == phase else 1 for pc in range(4096)]
                heads = self.route_cycle(sizes, 4)
                self.assertEqual([sum(sizes[pc] for pc in part) for part in heads], [17152] * 4)
                self.assertEqual(list(map(len, heads)), [1024] * 4)

    def test_balanced_cycles_keep_original_routes(self):
        for sizes in ([64 if pc % 4 == 0 else 1 for pc in range(4096)], [17] * 4096,
                      [2] * 128 + [1] * 256 + [2] * 128):
            count = 4 if len(sizes) == 4096 else 2
            expected = [[] for _ in range(count)]
            for pc in range(len(sizes)):
                expected[(pc // 128) % count].append(pc)
            self.assertEqual(self.route_cycle(sizes, count), expected)

    def test_partial_stripe_with_compact_head_and_graphs(self):
        sizes = ([3] * 128 + [1] * 128) * 2 + [64] * 3
        expected = [list(range(128)) + [512, 513, 514], list(range(128, 512))]
        for _ in range(2):
            self.assertEqual(self.route_cycle(sizes, 2, mixed=True), expected)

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
