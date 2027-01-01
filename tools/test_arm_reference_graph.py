"""Synthetic static execution variants. No game or worker required."""
from dataclasses import replace
import unittest
from unittest.mock import patch

import arm_native as arm
import native_graph
from reference_graph import records

BASE = 0x100000


def inventory(raw, pc=BASE):
    return arm.inventory([dict(pc=pc, hex=raw, sources=['entry'])], 1)[:2]


def plan(raw):
    blocks, spans = inventory(raw)
    graph, = native_graph.select_static(blocks, spans, arm.continuations(blocks), BASE)
    return blocks, graph


def rows(blocks, *graphs, compact=(), bridges=()):
    return list(records(blocks, graphs, arm.continuations(blocks), (), compact, bridges))


class ExecutionVariants(unittest.TestCase):
    def test_ordinary_retry_keeps_each_operand(self):
        blocks, _ = inventory('8907 4889fa 894704')
        first, _, last = rows(blocks)
        self.assertEqual(first[6][0], ('retry-each', 'm.affine_ram<1>(regs[7], 0LL, 8)'))
        self.assertIn('@guard0, 0, 4, 1)', first[6][1])
        self.assertIsNone(last[6][0])
        self.assertIn('@guard0, 4, 4, 1)', last[6][1])
        self.assertEqual(last[4], 2)

    def test_join_preserves_both_predecessors_and_ordered_choices(self):
        blocks, graph = plan('7502 eb02 eb00 ffe0')
        reference = rows(blocks, graph)
        keys = [row[:2] for row in reference]
        self.assertEqual(keys, sorted(set(keys)))
        self.assertEqual([kind for pc, kind in keys if pc == BASE + 6],
                         [f'graph/{BASE}/{BASE+2}', f'graph/{BASE}/{BASE+4}', 'ordinary'])
        # Graph layout and label numbers can change without changing edges.
        def relabel(indices):
            return tuple(len(graph.nodes)-1-k for k in indices)
        other = native_graph.Graph(relabel(graph.roots), tuple(
            replace(n, successors=relabel(n.successors)) for n in reversed(graph.nodes)))
        self.assertEqual(reference, rows(dict(reversed(blocks.items())), other))
        root, *rest = graph.nodes
        swapped = replace(root, successors=root.successors[::-1])
        changed = rows(blocks, replace(graph, nodes=(swapped, *rest)))
        self.assertEqual(keys, [row[:2] for row in changed])
        self.assertNotEqual(reference[0], changed[0])
        self.assertEqual(reference[0][7][1:3], ([BASE+2, BASE+4], [BASE+4, BASE+2]))

    def test_suffix_retry_charges_only_the_executed_prefix(self):
        blocks, graph = plan('90 488b07 488b4f08 ebf6')
        reference = rows(blocks, graph)
        retry = [r for r in reference if r[1] == f'graph/{BASE}/entry/retry']
        self.assertEqual([(r[0]-BASE, r[3], r[4]) for r in retry],
                         [(1, 9, 1), (4, 6, 2), (8, 2, 3)])
        self.assertEqual(retry[0][5][:4], (BASE, 10, 4, 'ordinary'))
        self.assertEqual(retry[0][6][0][0], 'if-offsets-disabled')
        ordinary = [r for r in reference if r[1] == 'ordinary']
        self.assertEqual(ordinary[0][5], (10, 4, 'resume'))
        self.assertIn('@guard1', ordinary[2][6][1])
        # The name of the fused window is incidental. Its offset is not.
        bind = arm.bind

        def renamed(*args, **kwargs):
            guards, operands = bind(*args, **kwargs)
            return ({k: (name.replace('window', 'ptr'), expr) for k, (name, expr) in guards.items()},
                    {k: op.replace('window', 'ptr') for k, op in operands.items()})

        with patch.object(arm, 'bind', renamed):
            self.assertEqual(reference, rows(blocks, graph))
        other, graph = plan('90 488b07 488b4f10 ebf6')
        self.assertNotEqual(reference, rows(other, graph))

    def test_forwarded_registers_on_ingress(self):
        for loads, expected in [('90', (None, False)), ('c57a1006', (8, True)),
                                ('c57a1006 c57a100b', (8, True, 9, True))]:
            blocks, graph = plan(f'{loads} eb00 {loads} ffe0')
            last = [r for r in rows(blocks, graph) if r[1].startswith('graph/')][-1]
            self.assertEqual(last[5][4][3:], expected)

    def test_carry_and_verified_return(self):
        blocks, graph = plan('e803000000 ffc0 c3 ffc2 c3')
        reference = rows(blocks, graph)
        self.assertEqual(reference[0][5][4][0], ('probe', (-8, 16)))
        self.assertEqual(reference[-2][5][4][0], ('carry', (0, 16)))
        self.assertEqual(reference[-2][7][:2], ('ret', [BASE + 5]))
        self.assertEqual(reference[-1][7], ('verified-ret', [BASE + 5]))

    def test_compact_head_and_owner_only_bridge(self):
        blocks, _ = inventory('90 c3')
        extra, _ = inventory('90 90', BASE + 4095)
        head, first, last = rows(blocks, compact={BASE}, bridges=extra.items())
        self.assertEqual(head, (BASE, 'compact', 2, 'resume'))
        self.assertEqual(first[:6], (BASE+4095, 'bridge', BASE+4095, 2, 0, (2, 2, 'return')))
        self.assertEqual(last[3:5], (1, 1))
        self.assertEqual(last[8:10], ('90', 'nop'))

    def test_specialized_frame_charges_in_call_order(self):
        # Two forwarded spills, CALL, leaf RET, caller RET.
        blocks, _ = inventory('5059 525b e801000000 c3 c3')
        frame = [r for r in rows(blocks) if r[1].startswith('frame/')]
        self.assertEqual([r[4] for r in frame], [0, 1, 2, 3, 4, 6, 5])
        self.assertEqual(frame[0][5], (7, 'ordinary', [(4, (-8, 8))], 2))
        self.assertEqual(frame[-1][7], [BASE + 9])


if __name__ == '__main__':
    unittest.main()
