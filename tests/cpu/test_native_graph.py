"""Offline planner checks using synthetic x86 code only."""
from array import array
from dataclasses import replace
from pathlib import Path
import sys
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


def choose(blocks, spans, offsets, *, weights=None):
    words = array('Q', (0 if p is None else BASE+p for p in offsets))
    return native_graph.select(blocks, spans, words, arm.continuations(blocks), weights=weights)


class StackForwardTest(unittest.TestCase):
    def emit(self, code, enabled=True):
        end = len(bytes.fromhex(code)) + 4
        blocks, spans = inventory([(0, code+' eb02'), (end, 'ffc1 c3')])
        graph, = choose(blocks, spans, [0, end, None]*4)
        output = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph],
                                    offsets={}, stack_forward=enabled))
        return output.split('L0: {', 1)[1].split('L1: {', 1)[0]

    def test_snapshot_and_disabled(self):
        code = '48890424 31c0 c5fa10442410 488b1424 488b0c24'
        original = self.emit(code, False)
        self.assertNotIn('spill', original)
        self.assertEqual(original.count('m.read('), 2)
        result = self.emit(code)
        self.assertLess(result.index('spill0 ='), result.index('m.write('))
        self.assertEqual(result.count('value = spill0;'), 2)
        self.assertNotIn('m.read(', result)
        for marker in ('m.write(', 'm.load_vec<', 'integer::logic(flags,', '--left;',
                       'm.record_entry(', 'regs[2] =', 'regs[1] ='):
            self.assertGreater(original.count(marker), 0)
            self.assertEqual(original.count(marker), result.count(marker))
        # Only the two direct reads (infallible under the matched grant)
        # lose their refusal paths. Keep the store and XMM fault paths.
        def exits(text):
            return [line for line in text.splitlines() if 'return save(' in line and 'm.read(' not in line]

        self.assertEqual(exits(original), exits(result))
        with self.assertRaises(ValueError):
            list(arm.emit({}, [], set(), stack_forward=True))

    def test_exact_width_and_redefinition(self):
        for code, bits in [('880424 8a1424', 8), ('66890424 668b1424', 16),
                           ('890424 8b1424', 32), ('48890424 488b1424', 64),
                           ('48c70424ffffffff 488b1424', 64)]:
            with self.subTest(bits=bits):
                result = self.emit(code)
                self.assertIn('value = spill0;', result)
                self.assertIn(f'spill0 = uint{bits}_t(', result)
        result = self.emit('48890424 48890c24 488b1424')
        self.assertIn('value = spill1;', result)
        self.assertNotIn('spill0', result)

    def test_proof_and_aliases(self):
        # Disjoint checked writes and affine changes preserve the original bytes.
        for code in ('48890424 48894c2408 488b1424', '48890424 4889e5 488b5500',
                     '48890424 4883ec08 488b542408'):
            self.assertIn('value = spill0;', self.emit(code))
        for mid in ('488906', '48894c2407', '894c24fd', '4889e5 894d04',
                    '48890c34', '48010c24', 'c5fa110c24', 'c5fa100424', '4889dc', '50 59', 'f7f1'):
            with self.subTest(mid=mid):
                self.assertNotIn('spill', self.emit('48890424 '+mid+' 488b1424'))
        for code in ('48890424 8b1424', '890424 488b1424', '48894500 488b5500',
                     '48890424 488b542401', '48890424 5a'):
            self.assertNotIn('spill', self.emit(code))

    def test_no_edge_or_ret_forwarding(self):
        blocks, spans = inventory([(0, '48890424 eb02'), (8, '488b1424 48890424 c3')])
        graph, = choose(blocks, spans, [0, 8, None]*4)
        result = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph],
                                    offsets={}, stack_forward=True))
        self.assertNotIn('spill', result)
        self.assertIn('uint64_t target; if (!m.read(', result.split('L1: {', 1)[1])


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
            with self.assertRaises(ValueError):
                list(arm.emit(blocks, spans, set(), graphs=[unsafe]))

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
        graph, = choose(blocks, spans, path)
        ret = next(v for v in graph.nodes if v.kind == 'ret')
        self.assertEqual([graph.nodes[j].pc-BASE for j in ret.successors],
                         [37, 53, 69, 85])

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
