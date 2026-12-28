"""Synthetic training traces for shared graph branch preferences."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
import graph_flags
import graph_hot
import native_graph
from native_integer import zero_flag_edge
from native_graph import Block, Graph

A, B, C, D, X = range(1, 6)
GRAPH = Graph((0,), (Block(A, 1, 2, 'branch', (1, 2)),
                     Block(B, 1, 5, 'call', (3,)),
                     Block(C, 5, 9, 'branch', (3,)),
                     Block(D, 1, 1, 'ret', (0,))))


class HotTest(unittest.TestCase):
    def test_rank_and_side_exit(self):
        # C is not a root. After the unknown entry its visits earn no credit.
        words = [A, B, D, X, C, D] * 2 + [A, C, D]
        self.assertEqual(graph_hot.paths([GRAPH], words, 1), ((A, C, D),))
        self.assertEqual(graph_hot.paths([GRAPH], words, 2), ((A, C, D), (A, B, D)))
        self.assertEqual(graph_hot.paths([GRAPH], [B, C, D, X], 16), ())

    def test_disjoint_chunks_and_ties(self):
        words = [A, B, D] * 22
        self.assertEqual(graph_hot.paths([GRAPH], words, 3),
                         (tuple(words[32:64]), tuple(words[:32]), (B, D)))

    def test_shared_preferences(self):
        blocks = {A: [(None, [], [C, B], 4)], B: [(None, [], [D, X], None)],
                  C: [(None, [], [D, X], 5)], D: [(None, [], [], None)]}
        hits = {(A, X): 99, (A, C): 3, (A, B): 3, (B, X): 99, (B, D): 2,
                (C, D): 2, (C, X): 4, (D, X): 99}
        words = [A, C, D, A, B, D]
        self.assertEqual(graph_hot.select([GRAPH], blocks, hits, 16, words),
                         {A: B, B: D, C: X, D: None})

    def test_hot_return_keeps_real_target_checks(self):
        # Two CALL sites share a RET. The later continuation is hotter.
        rows = [dict(pc=pc, hex=code, retired=1) for pc, code in
                [(0x1000, 'e80b000000 ffe0'), (0x1008, 'e803000000 ffe0'), (0x1010, 'c3')]]
        blocks, spans, observed = arm.inventory(rows, len(rows))
        words = [0x1000, 0x1010, 0x1005, 0]*2 + [0x1008, 0x1010, 0x100d, 0]*3
        hits = {}
        graphs = native_graph.select(blocks, spans, words, arm.continuations(blocks), weights=hits)
        hot = graph_hot.select(graphs, blocks, hits, 16, words)
        self.assertEqual(hot[0x1010], 0x100d)

        def render(**options):
            return '\n'.join(arm.emit(blocks, spans, observed, graphs=graphs, offsets=hits, **options))

        ordinary = render()
        self.assertEqual(ordinary, render(hot={}))
        self.assertLess(ordinary.index('if (target == 0x1005ULL)'), ordinary.index('if (target == 0x100dULL)'))
        body = render(hot=hot).split('L4: {')[1].split('\n}')[0]
        first = body.index('if (target == 0x100dULL) [[likely]]')
        second = body.index('if (target == 0x1005ULL)')
        self.assertLess(body.index('m.read('), first)
        self.assertLess(body.index('!m.memory.text(target)'), first)
        self.assertLess(first, second)
        self.assertLess(second, body.index('return save(target'))

    def test_jne_equal_fallthrough(self):
        for delta, expected in [('10', True), ('00', False)]:
            rows = [dict(pc=0x1000, hex='39d0 75' + delta, retired=1)]
            blocks, _, _ = arm.inventory(rows, 1)
            self.assertEqual(zero_flag_edge(blocks[0x1000], 0x1004), expected)

    def test_zero_requires_all_ingresses(self):
        def plan(first='39d0 741c', second='39d0 7414', roots=(0, 1)):
            rows = [dict(pc=pc, hex=code, retired=1) for pc, code in
                    [(0x1000, first), (0x1008, second), (0x1020, '01d0 eb10')]]
            blocks, _, _ = arm.inventory(rows, len(rows))
            graph = Graph(roots, (Block(0x1000, 2, 4, 'branch', (2,)),
                                  Block(0x1008, 2, 4, 'branch', (2,)),
                                  Block(0x1020, 2, 4, 'direct', ())))
            return graph_flags.plan(graph, blocks, {0x1000: 0x1020, 0x1008: 0x1020})

        self.assertEqual(plan().zero, {2})
        self.assertEqual(plan(first='85c0 741c').zero, {2})
        self.assertFalse(plan(roots=(0, 1, 2)).zero)
        self.assertFalse(plan(second='39d0 7514').zero)  # JNE taken
        self.assertFalse(plan(first='01d0 741c').zero)   # ADD can wrap

    def test_limits(self):
        for limit in (0, True, 65):
            with self.assertRaises(ValueError):
                graph_hot.paths([GRAPH], [], limit)
        with patch.object(graph_hot.graph_prefix, 'MAX_PREFIXES', 1):
            with self.assertRaisesRegex(ValueError, 'too many'):
                graph_hot.paths([GRAPH], [A, 0, A, B], 1)


if __name__ == '__main__':
    unittest.main()
