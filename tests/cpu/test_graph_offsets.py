"""Synthetic graph checks for the RSP offset planner."""
from collections import Counter
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
from graph_grants import bind_node
from graph_offsets import frame_pointer, plan
from native_graph import Block, Graph

SP = '488b0424'
BP = '488b4500'


def build(*nodes, roots=(0,), weights=(), bp=False):
    def pc(k):
        return 0x100000 + 256*k
    blocks = {}
    vertices = []
    for k, (code, successors) in enumerate(nodes):
        raw = bytes.fromhex(code)
        seq = [(i, *arm.lower(i)) for i in arm.decoder.disasm(raw, pc(k))]
        assert sum(i.size for i, *_ in seq) == len(raw)
        blocks[pc(k)] = seq
        vertices.append(Block(pc(k), len(seq), len(raw), '', successors))
    graph = Graph(roots, tuple(vertices))
    hits = Counter({(pc(u), pc(v)): n for u, v, n in weights})
    if bp:
        return frame_pointer(graph, blocks, arm.fuse)
    result = plan(graph, blocks, arm.fuse, hits) if hits else plan(graph, blocks, arm.fuse)
    return result, list(blocks.values())


class GraphOffsetsTest(unittest.TestCase):
    def test_rbp_chain(self):
        probes, inherited, slots = build(('90', (1,)), (BP, (2,)), (SP, (3,)),
                                         ('c5f82845f0', (0,)), bp=True)
        self.assertEqual(probes, {1: (-16, 24)})
        self.assertEqual(inherited, {2, 3})
        self.assertEqual(set(slots), {(1, 0), (3, 0)})
        self.assertIn('bp_proof, 16, 8, true)', slots[1, 0])
        self.assertIn('bp_proof, 0, 16, true)', slots[3, 0])

    def test_rbp_boundaries(self):
        for op in ('40b501', '6689c5', '89c5', '4889c5', 'c5fa2ce8', '5d'):
            with self.subTest(op=op):
                self.assertFalse(build((BP+op, (1,)), (BP, ()), bp=True)[0])
        self.assertFalse(build((BP, (1,)), (BP, ()), roots=(0, 1), bp=True)[0])
        self.assertFalse(build((BP, (1, 2)), (BP, (2,)), (BP, ()), bp=True)[0])
        self.assertFalse(build((BP, (1,)), ('488b8500010000', ()), bp=True)[0])
        self.assertFalse(build((BP+BP, (1,)), ('90', ()), bp=True)[0])

    def test_call_with_multiple_entries(self):
        p, _ = build(('e800000000', (1,)), ('c3', (2,)), (SP, ()), roots=(0, 1, 2))
        self.assertEqual(p.ranges, {0: (-8, 16), 1: (0, 16), 2: (-8, 16)})
        self.assertEqual(p.carry, {(0, 1), (1, 2)})
        self.assertEqual(p.slots[0, 0], p.slots[1, 0])
        self.assertEqual(p.slots[2, 0], 'm.operand<false>(anchor + 0x8ULL, proof, 8, 8, true)')

    def test_weighted_diamond(self):
        # Weights pick which join edge must refresh. A trace-only edge can
        # never become a valid transition.
        for hot, cold, depth in [(1, 2, 8), (2, 1, 16)]:
            p, _ = build((SP, (1, 2)), ('50', (3,)), (SP+'4883ec10', (3,)), (SP, ()),
                         weights=[(0, 1, 50), (0, 2, 49), (hot, 3, 30),
                                  (cold, 3, 1), (0, 3, 1000)])
            self.assertEqual(p.carry, {(0, 1), (0, 2), (hot, 3)})
            self.assertEqual(p.ranges[0], (-depth, 8+depth))
            self.assertEqual(p.ranges[3], (0, 8+depth))

    def test_backedge(self):
        p, _ = build(('50', (1,)), ('58', (0,)))
        self.assertEqual(p.carry, {(0, 1), (1, 0)})
        p, _ = build(('50', (1,)), (SP, (0,)))
        self.assertEqual(p.carry, {(0, 1)})
        p, _ = build(('50', (0,)))
        self.assertEqual(p.carry, set())
        self.assertEqual(p.ranges[0], (-8, 8))

    def test_kill_and_rebase(self):
        for op in ('40b401', '6689c4', '89c4', '4889c4', 'c4e1fa2ce0', 'c5fa2ce0'):
            with self.subTest(op=op):
                p, seqs = build((SP+op+SP+SP, (1,)), (SP, ()))
                self.assertEqual(p.carry, set())
                self.assertEqual(set(p.slots), {(0, 0), (1, 0)})
                guards, refs = bind_node(0, seqs[0], p.slots, arm.bind, arm.fuse)
                self.assertEqual(set(guards), {2})
                self.assertIn('regs[4]', guards[2][1])
                self.assertIn('window2', refs[3])

    def test_aliases_and_dual_operands(self):
        # Save SP in BP, clobber SP, restore it. Do not infer BP on entry.
        # PUSH [RSP] shifts RSP without binding either operand.
        p, _ = build((BP+'4889e54889c4'+BP+'4889ecff3424', (1,)), (SP+BP, ()))
        self.assertEqual(set(p.slots), {(0, 3), (1, 0)})
        self.assertEqual(p.carry, {(0, 1)})
        self.assertEqual(p.ranges, {0: (-8, 16), 1: (0, 16)})

    def test_far_slots_and_no_use(self):
        p, _ = build((SP, (1,)), ('488b842400100000', (2,)), ('90', ()))
        self.assertFalse(p.carry)
        self.assertEqual(p.ranges, {0: (0, 8), 1: (4096, 8)})
        p, _ = build(('90', (1,)), (BP, (0,)))
        self.assertFalse(p.carry or p.slots or p.ranges)

    def test_fused_vector_width(self):
        p, seqs = build(('50', (1,)), ('c5f828442410'+SP, ()))
        self.assertEqual(p.ranges, {0: (-8, 32), 1: (0, 32)})
        self.assertIn(', 16, 16, true)', p.slots[1, 0])
        self.assertFalse(bind_node(1, seqs[1], p.slots, arm.bind, arm.fuse)[0])


if __name__ == '__main__':
    unittest.main()
