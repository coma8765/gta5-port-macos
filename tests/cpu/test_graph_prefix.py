"""Synthetic graph-prefix checks and an offline generator integration test."""
from array import array
from collections import Counter, namedtuple
from dataclasses import replace
from itertools import product
from pathlib import Path
from tempfile import TemporaryDirectory
import json
import struct
import subprocess
import sys
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
sys.path.insert(0, str(TOOLS))
import graph_prefix

# Mirror native_graph's data layout. Successors and roots are node indices.
Graph = namedtuple('Graph', 'roots nodes')
Block = namedtuple('Block', 'pc steps size kind successors')
A, B, C, D, X, Y, UNKNOWN = range(0x1000, 0x1700, 0x100)
MAIN = Graph((0, 1), (Block(A, 2, 11, 'branch', (1, 2)),
                      Block(B, 3, 15, 'call', (3,)),
                      Block(C, 5, 19, 'call', (3,)),
                      Block(D, 7, 23, 'ret', (0, 1))))
OTHER = Graph((0,), (Block(X, 11, 29, 'direct', (1,)),
                     Block(Y, 13, 31, 'indirect', ())))
GRAPHS = (OTHER, MAIN)


def fragments(graphs, words):
    """Consume a maximal legal fragment in one slice, then retry its boundary."""
    roots = {g.nodes[k].pc: g for g in graphs for k in g.roots}
    i = 0
    while i < len(words):
        g = roots.get(words[i])
        if g is None:
            i += 1
            continue
        start = i
        by_pc = {node.pc: node for node in g.nodes}
        while i < len(words):
            node = by_pc[words[i]]
            i += 1
            if i == len(words) or words[i] not in [g.nodes[j].pc for j in node.successors]:
                break
        yield tuple(words[start:i])


def ranking(graphs, words):
    # Exhaustively rescan the tiny trace for each chosen prefix. Only a
    # selected parent may make another path available for the next round.
    recorded = list(fragments(graphs, words))
    pending = Counter((p[0],) for p in recorded)
    result = []
    while pending:
        path = min(pending, key=lambda p: (-pending[p], p))
        result.append(path)
        del pending[path]
        if len(path) < 64:
            children = Counter(p[:len(path)+1] for p in recorded
                               if len(p) > len(path) and p[:len(path)] == path)
            pending.update({p: count for p, count in children.items() if count >= 128})
    return tuple(result)


def account(graphs, words, paths):
    steps = {node.pc: node.steps for g in graphs for node in g.nodes}
    totals = Counter()
    for path in fragments(graphs, words):
        n = max((len(p) for p in paths if path[:len(p)] == p), default=0)
        if n:
            totals['starts'] += 1
            totals['visits'] += n
            totals['steps'] += sum(steps[pc] for pc in path[:n])
            totals['continuations'] += n < len(path)
    return tuple(totals[k] for k in ('starts', 'visits', 'steps', 'continuations'))


class PrefixTest(unittest.TestCase):
    def replay(self, words, paths, expected=None, graphs=GRAPHS):
        result = graph_prefix.replay(graphs, array('Q', words), paths)
        actual = tuple(result[k] for k in ('starts', 'visits', 'steps', 'continuations'))
        self.assertEqual(actual, account(graphs, words, paths))
        if expected is not None:
            self.assertEqual(actual, expected)

    def test_global_ties_and_parent_closure(self):
        words = [X, Y, 0, A, C, D, 0, A, B, D, 0] * 128
        expected = ((A,), (A, B), (A, B, D), (A, C), (A, C, D), (X,), (X, Y))
        self.assertEqual(ranking(GRAPHS, words), expected)
        for graphs in (GRAPHS, GRAPHS[::-1]):
            for cap in range(1, len(expected) + 2):
                self.assertEqual(graph_prefix.select(graphs, array('Q', words), cap), expected[:cap])

    def test_threshold_and_history(self):
        # Both call sites reach D, but only one context meets the cutoff.
        words = [A, B, D, 0] * 127 + [A, C, D, 0] * 128 + [B]
        self.assertEqual(graph_prefix.select(GRAPHS, words, 512),
                         ((A,), (A, C), (A, C, D), (B,)))
        words += [0, A, B, D]
        self.assertEqual(graph_prefix.select(GRAPHS, words, 512),
                         ((A,), (A, B), (A, B, D), (A, C), (A, C, D), (B,)))

    def test_cuts_and_redispatch(self):
        words = [0, UNKNOWN, C, D, Y, 0] * 128
        self.assertEqual(graph_prefix.select(GRAPHS, words, 512), ())
        self.replay(words, (), (0, 0, 0, 0))
        for cut in (0, UNKNOWN):
            self.assertEqual(graph_prefix.select(GRAPHS, [A, cut, C, D] * 128, 4), ((A,),))
        # A -> D and D -> X are absent. A cut never implies a continuation.
        self.replay([A, D, X, Y, 0, X, UNKNOWN, B, D, X],
                    ((A,), (B,), (B, D), (X,), (X, Y)), (5, 7, 58, 0))

    def test_no_reentry_after_divergence(self):
        # A legal internal edge to another root does not start a second prefix.
        self.replay([A, B, D, A, C, D, B, D], ((B,), (B, D)), (0, 0, 0, 0))
        self.replay([A, B, D, A, C, D, B, D, 0, B, D],
                    ((A,), (B,), (B, D)), (2, 3, 12, 1))
        self.replay([A, B, D, B, D, A], ((A,), (A, B), (A, B, D),
                                        (A, B, D, A), (B,)), (1, 3, 12, 1))

    def test_depth_and_global_limits(self):
        graphs = tuple(Graph((0,), (Block(i, 2, 8, 'direct', (0,)),))
                       for i in range(0x2000, 0x2900, 0x100))
        words = sum(([g.nodes[0].pc] * 67 + [0] for g in graphs[::-1]), []) * 128
        expected = tuple((g.nodes[0].pc,) * n for g in graphs for n in range(1, 65))
        self.assertEqual(graph_prefix.select(graphs, words, 512), expected[:512])
        self.replay([0x2000] * 66, expected[:512], (1, 64, 128, 1), graphs)
        costs, needs = graph_prefix.execution(graphs, expected[:128])
        self.assertEqual(needs, {0x2000: 128, 0x2100: 128})
        self.assertEqual(costs[(0x2000,) * 64], 128)
        with self.assertRaises(ValueError):
            graph_prefix.execution(graphs, expected[:129])
        for bad in (expected[:513], expected[:64] + ((0x2000,) * 65,)):
            with self.assertRaises(ValueError):
                graph_prefix.replay(graphs, [0x2000], bad)
        for cap in (0, -1, 513):
            with self.assertRaises(ValueError):
                graph_prefix.select(graphs, words, cap)

    def test_forged_paths(self):
        for bad in (((),), ((0,),), ((UNKNOWN,),), ((C,),), ((A,), (A,)),
                    ((A, B), (A,)), ((A,), (A, B, D)), ((A,), (A, X)),
                    ((A,), (A, D)), ((A,), (A, UNKNOWN)), ((B,), (B, C))):
            with self.subTest(paths=bad), self.assertRaises(ValueError):
                graph_prefix.replay(GRAPHS, [X, Y], bad)
            with self.subTest(execution=bad), self.assertRaises(ValueError):
                graph_prefix.execution(GRAPHS, bad)

    def test_invalid_inputs_and_resource_caps(self):
        for graphs in ((MAIN, MAIN), (MAIN._replace(roots=(4,)),),
                       (MAIN._replace(roots=(0, 0)),)):
            with self.assertRaises(ValueError):
                graph_prefix.select(graphs, [A], 1)
        for pc in (-1, True, 1 << 64):
            with self.assertRaises(ValueError):
                graph_prefix.replay(GRAPHS, [pc], ())
        with patch.object(graph_prefix, 'MAX_WORDS', 2):
            with self.assertRaises(ValueError):
                graph_prefix.select(GRAPHS, iter([0, 0, 0]), 1)
        with patch.object(graph_prefix, 'MAX_PREFIXES', 2):
            with self.assertRaises(ValueError):
                graph_prefix.select(GRAPHS, [A, B, D], 1)

    def test_executable_budgets_and_stale_inventory(self):
        paths = ((A,), (A, C), (A, B), (A, B, D), (B,), (B, D), (A, C, D))
        costs, needs = graph_prefix.execution(GRAPHS, paths)
        self.assertEqual([costs[path] for path in paths], [2, 7, 5, 12, 3, 10, 14])
        self.assertEqual(needs, {A: 14, B: 10})
        with self.assertRaises(ValueError):
            graph_prefix.execution((Graph((0,), (Block(A, 65, 65, 'direct', ()),)),), ((A,),))

        # A forged short cost would authorize execution beyond the budget.
        import arm_native as arm
        import native_graph
        rows = [dict(pc=A, hex='90eb00ebfb', retired=1)]
        blocks, spans, observed = arm.inventory(rows, 1)
        graph, = native_graph.select(blocks, spans, [A, A+3, 0] * 150, arm.continuations(blocks))
        selected = ((A,), (A, A+3))
        stale = replace(graph, nodes=(replace(graph.nodes[0], steps=1), graph.nodes[1]))
        for graphs, offsets, bad in [((stale,), {}, selected), ((graph,), None, selected),
                                     ((graph,), {}, ((A,), (A, A))), ((graph,), {}, ((A+2,),))]:
            with self.assertRaises(ValueError):
                next(arm.emit(blocks, spans, observed, graphs=graphs, offsets=offsets, prefixes=bad))

    def test_study_cli_keeps_generated_code(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            raw, header = root / 'input.bin', root / 'program.hpp'
            raw.write_bytes(bytes.fromhex('eb00ebfc'))
            base = 0x100000

            def trace(name, words):
                path = root / name
                path.write_bytes(struct.pack(f'<{len(words)}Q', *words))
                return path

            train = trace('train', [base, base+2, 0] * 150)
            # The second block is a graph root, but was never a training root.
            held = trace('held', [base+2, 0] * 150)
            short = trace('short', [base, base+2, 0, base])
            command = [sys.executable, '-B', TOOLS / 'arm_native.py', '--raw', raw,
                       '--base', hex(base), '--output', header, '--graph-trace', train,
                       '--graph-offsets']
            for options in (['--graph-prefix-study', '0'], ['--graph-prefix-study', '513'],
                            ['--graph-prefix-replay', held], ['--graph-prefix-nodes', '0'],
                            ['--graph-prefix-nodes', '129'],
                            ['--graph-prefix-nodes', '1', '--graph-prefix-study', '1'],
                            ['--graph-prefix-nodes', '1', '--graph-prefix-replay', held]):
                rejected = subprocess.run(command + options, capture_output=True)
                self.assertEqual(rejected.returncode, 2)
                self.assertFalse(header.exists())
            missing_offsets = subprocess.run(command[:-1] + ['--graph-prefix-nodes', '1'],
                                             capture_output=True)
            self.assertEqual(missing_offsets.returncode, 2)
            self.assertFalse(header.exists())
            normal = subprocess.check_output(command, text=True)
            self.assertNotIn('ARM_GRAPH_PREFIX ', normal)
            original = header.read_bytes()
            self.assertTrue(original)
            header.unlink()
            study = subprocess.check_output(command + [
                '--graph-prefix-study', '2', '--graph-prefix-replay', held,
                '--graph-prefix-replay', short], text=True)
            self.assertEqual(header.read_bytes(), original)
            marker, = [line for line in study.splitlines() if line.startswith('ARM_GRAPH_PREFIX ')]
            result = json.loads(marker.split(' ', 1)[1])
            self.assertEqual((result['limit'], result['copies']), (2, 2))
            keys = ('starts', 'visits', 'steps', 'continuations')
            samples = [result['training'], *result['replays']]
            self.assertEqual([tuple(s[k] for k in keys) for s in samples],
                             [(150, 300, 300, 0), (0, 0, 0, 0), (2, 3, 3, 0)])

            self.assertNotIn(b'// prefix', original)
            for limit in (1, 2, 128):
                header.unlink()
                built = subprocess.check_output(command + ['--graph-prefix-nodes', str(limit)], text=True)
                copies = min(limit, 2)
                self.assertIn(f'experimental graph prefix copies {copies}', built.splitlines())
                generated = header.read_text()
                self.assertEqual(generated.count('// prefix'), copies)
                self.assertEqual(generated.count('m.record_entry('), 2 + copies)
                self.assertEqual(generated.count('X0: {'), 1)

    def test_small_model(self):
        training = [A, B, D, B, D, 0, A, C, D, A, C, 0, B, D, A, 0, X, Y, 0] * 128
        # Exhaust legal and illegal triples, mixed with entries and explicit cuts.
        held_out = [pc for t in product((0, UNKNOWN, A, B, C, D, X, Y), repeat=3)
                    for pc in (*t, 0)]
        expected = ranking(GRAPHS, training)
        for cap in (1, 3, 8, 128):
            paths = graph_prefix.select(GRAPHS, training, cap)
            self.assertEqual(paths, expected[:cap])
            self.replay(training, paths)
            self.replay(held_out, paths)


if __name__ == '__main__':
    unittest.main()
