"""Offline planner checks using synthetic x86 code only."""
from array import array
from dataclasses import replace
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
import graph_scalar
import native_graph

BASE = 0x100000


def inventory(images):
    rows = [dict(pc=BASE+offset, hex=bytes.fromhex(raw).hex(), retired=1)
            for offset, raw in images]
    return arm.inventory(rows, len(rows))[:2]


def choose(blocks, spans, offsets, *, weights=None, expanded=False):
    words = array('Q', (0 if p is None else BASE+p for p in offsets))
    return native_graph.select(blocks, spans, words, arm.continuations(blocks),
                               weights=weights, expanded=expanded)


class GraphTest(unittest.TestCase):
    def test_calls(self):
        # CALL +8, INC / RET, INC / RET. Neither the continuation nor an
        # observed unrelated return is an authorized direct CALL edge.
        blocks, spans = inventory([(0, 'e803000000 ffc0 c3 ffc2 c3')])
        path = [0, 8, 5, None] * 3
        graphs = choose(blocks, spans, path + [0, 5, 8, 0, None] * 50)
        self.assertEqual(len(graphs), 1)
        self.assertEqual([(v.pc-BASE, v.steps, v.size, v.kind, v.successors)
                          for v in graphs[0].nodes],
                         [(0, 1, 5, 'call', (2,)), (5, 2, 3, 'ret', ()),
                          (8, 2, 3, 'ret', (1,))])
        self.assertEqual(choose(blocks, spans, [0, 8, 5]), [])
        for cut in (None, 1, 4096):
            self.assertEqual(choose(blocks, spans, [0, cut, 8, None]*8), [])
        with self.assertRaises(ValueError):
            choose(blocks, [], path)
        with self.assertRaises(ValueError):
            choose(blocks, [(BASE, bytes(11))], path)
        i, body, _, cc = blocks[BASE][0]
        blocks[BASE][0] = (i, body, [BASE+5, BASE+8], cc)
        with self.assertRaises(ValueError):
            choose(blocks, spans, path)

    def test_emission_rejects_stale_plans(self):
        blocks, spans = inventory([(0, 'e803000000 ffc0 c3 ffc2 c3')])
        graph, = choose(blocks, spans, [0, 8, 5, None]*3)
        call, cont, ret = graph.nodes
        for unsafe in (
            replace(graph, roots=(-1,)),
            replace(graph, nodes=(replace(call, size=1), cont, ret)),
            replace(graph, nodes=(call, cont, replace(ret, successors=(0,)))),
            replace(graph, nodes=(call, cont, replace(ret, successors=(3,)))),
            replace(graph, nodes=(call, cont, replace(ret, steps=1))),
        ):
            for expanded in (False, True):
                with self.assertRaises(ValueError):
                    list(arm.emit(blocks, spans, set(), graphs=[unsafe], expanded_graphs=expanded))

    def test_branch(self):
        blocks, spans = inventory([(0, '7502 eb02 eb00 ffe0')])
        path = [0, 2, 6, 0, 4, 6, None]*5
        graph, = choose(blocks, spans, path)
        self.assertEqual(graph.nodes[0].successors, (1, 2))
        self.assertEqual(graph.nodes[0].kind, 'branch')
        self.assertEqual(graph.nodes[-1].kind, 'indirect')
        self.assertEqual(graph.nodes[-1].successors, ())

    def test_scalar_weights(self):
        # Each arm forwards one load to a store, XMM0 vs XMM8.
        blocks, spans = inventory([(0, '750a c5fa1006 c5fa1107 eb0a c57b1006 c57b1107 eb00 ffe0')])
        for left, right, expected in [(3, 3, 0), (3, 7, 8), (7, 3, 0)]:
            path = [0, 2, 22, None]*left + [0, 12, 22, None]*right
            hits = {}
            graph, = choose(blocks, spans, path, weights=hits)
            self.assertEqual(graph_scalar.plan(graph, blocks, hits).reg, expected)

    def test_scalar_cyclic_join(self):
        # Two external roots load XMM8 at different widths. Both reach
        # the same store, which branches back to the roots via a loop.
        blocks, spans = inventory([(0, 'c57a1006 eb06 c57b1003 eb00 c5791307 75f4 ebec')])
        graph, = choose(blocks, spans, [0, 12, 6, 12, 18, 0, None]*3)
        graph = replace(graph, roots=(0, 1))
        self.assertEqual(graph_scalar.plan(graph, blocks, {}),
                         graph_scalar.Plan(8, frozenset({2, 3})))
        # An external entry at the store, or a different lowering on
        # just one predecessor, prevents forwarding at the join.
        direct = replace(graph, roots=(0, 1, 2))
        self.assertIsNone(graph_scalar.plan(direct, blocks, {}).reg)
        i, _, out, cc = blocks[BASE+6][0]
        blocks[BASE+6][0] = (i, ['other_vector_helper();'], out, cc)
        self.assertIsNone(graph_scalar.plan(graph, blocks, {}).reg)

    def test_scalar_barrier(self):
        # An independent XMM0 load preserves XMM8. A vector helper in
        # the same position must force publication before the last store.
        for middle, expected in [('c5fa1006', 8), ('c5ba58d3', None)]:
            blocks, spans = inventory([(0, f'c57a1006 {middle} c5791307 eb00 ffe0')])
            graph, = choose(blocks, spans, [0, 14, None]*3)
            self.assertEqual(graph_scalar.plan(graph, blocks, {}).reg, expected)

    def test_shared_return(self):
        images = [(128, 'c3')]
        path = []
        for k in range(6):
            address = k*16
            rel = (128-address-5).to_bytes(4, 'little')
            images.append((address, 'e8'+rel.hex()+' ffe0'))
            path.extend([address, 128, address+5, None]*(k+2))
        blocks, spans = inventory(images)
        for expanded in (False, True):
            graph, = choose(blocks, spans, path, expanded=expanded)
            ret = next(v for v in graph.nodes if v.kind == 'ret')
            self.assertEqual([graph.nodes[j].pc-BASE for j in ret.successors],
                             [37, 53, 69, 85])

    def test_expanded_limits(self):
        # Every ring exceeds both node limits. There are more independent
        # rings than either graph budget can retain.
        ring = 'eb00'*128 + 'e9' + (-261).to_bytes(4, 'little', signed=True).hex()
        blocks, spans = inventory([(512*k, ring) for k in range(25)])
        path = []
        for k in range(25):
            path.extend([512*k+2*j for j in range(129)]*4 + [None])
        graphs = choose(blocks, spans, path, expanded=True)
        self.assertEqual(graphs, choose(dict(reversed(blocks.items())), spans, path, expanded=True))
        self.assertEqual(len(graphs), 24)
        self.assertEqual(len({node.pc for g in graphs for node in g.nodes}), 24*128)
        for g in graphs:
            self.assertEqual((len(g.nodes), len(g.roots)), (128, 16))
            reached = set(g.roots)
            todo = list(g.roots)
            while todo:
                for j in g.nodes[todo.pop()].successors:
                    if j not in reached:
                        reached.add(j)
                        todo.append(j)
            self.assertEqual(len(reached), 128)
        # Validation has to use the same preset. Selecting a larger
        # plan must not change default limits in this process.
        starts = [pc for pc, _ in spans]
        hints = arm.continuations(blocks)
        g = graphs[0]
        native_graph.validate(g, blocks, spans, starts, hints, expanded=True)
        with self.assertRaisesRegex(ValueError, 'invalid graph size'):
            native_graph.validate(g, blocks, spans, starts, hints)
        for bad in (replace(g, roots=tuple(range(17))), replace(g, nodes=g.nodes+(g.nodes[0],))):
            with self.assertRaisesRegex(ValueError, 'invalid graph size'):
                native_graph.validate(bad, blocks, spans, starts, hints, expanded=True)
        self.assertEqual(len(choose(blocks, spans, path)), 12)

    def test_expanded_cli(self):
        with tempfile.TemporaryDirectory() as folder:
            code, trace, out = (Path(folder)/name for name in ('image', 'trace', 'header'))
            code.write_bytes(b'\xeb\x00'*127 + b'\xe9' + (-259).to_bytes(4, 'little', signed=True))
            trace.write_bytes(b''.join((BASE+2*k).to_bytes(8, 'little') for k in range(128))*4)
            cmd = [sys.executable, '-B', arm.__file__, '--raw', code, '--base', str(BASE), '--output', out]
            option = '--graph-expanded'
            failed = subprocess.run([*cmd, option], capture_output=True, text=True)
            self.assertEqual(failed.returncode, 2)
            self.assertIn(option+' requires --graph-trace', failed.stderr)
            self.assertFalse(out.exists())
            result = subprocess.check_output([*cmd, option, '--graph-trace', trace, '--graph-offsets'], text=True)
            self.assertIn('experimental graphs 1 blocks 128', result)
            self.assertIn(f'void graph{BASE}(Machine& m)', out.read_text())

    def test_expanded_disjoint_and_default(self):
        blocks, spans = inventory([(0, 'eb00 eb00 ebfa')])
        path = [0, 2, 4, None]*4
        stock = choose(blocks, spans, path)
        before = list(arm.emit(blocks, spans, set(), graphs=stock, offsets={}))
        large = choose(blocks, spans, path, expanded=True)
        self.assertEqual(large, stock)
        self.assertEqual(before, list(arm.emit(blocks, spans, set(), graphs=large,
                                               offsets={}, expanded_graphs=True)))
        # Distinct roots cannot hide an overlapping internal block.
        plans = [replace(large[0], roots=(entry,)) for entry in (0, 1)]
        with self.assertRaisesRegex(ValueError, 'overlapping graph block'):
            list(arm.emit(blocks, spans, set(), graphs=plans, expanded_graphs=True))
        self.assertEqual(before, list(arm.emit(blocks, spans, set(), graphs=stock, offsets={})))

    def test_bounds_and_order(self):
        # Fifteen disjoint 72-block rings, each too large for one graph.
        ring = 'eb00'*71 + 'e9' + (-147).to_bytes(4, 'little', signed=True).hex()
        blocks, spans = inventory([(k*256, ring) for k in range(15)])
        path = []
        for k in range(15):
            path.extend([k*256+j*2 for j in range(72)]*4 + [None])
        graphs = choose(blocks, spans, path)
        self.assertEqual(graphs, choose(dict(reversed(blocks.items())), spans, path))
        self.assertEqual(len(graphs), 12)
        seen = set()
        for g in graphs:
            self.assertTrue(0 < len(g.roots) <= 8)
            self.assertTrue(0 < len(g.nodes) <= 64)
            reached = set(g.roots)
            queue = list(g.roots)
            while queue:
                v = g.nodes[queue.pop()]
                self.assertNotIn(v.pc, seen)
                seen.add(v.pc)
                for j in v.successors:
                    if j not in reached:
                        reached.add(j)
                        queue.append(j)
            self.assertEqual(reached, set(range(len(g.nodes))))


if __name__ == '__main__':
    unittest.main()
