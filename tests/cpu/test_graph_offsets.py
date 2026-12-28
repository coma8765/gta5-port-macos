"""Synthetic graph checks for the RSP offset planner."""
from collections import Counter
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
from graph_grants import bind_node
from graph_offsets import frame_prefixes, from_stack, plan
from native_graph import Block, Graph

SP = '488b0424'
BP = '488b4500'


def build(*nodes, roots=(0,), weights=(), frames=False, prefixes=False):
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
    result = plan(graph, blocks, arm.fuse, hits) if hits else plan(graph, blocks, arm.fuse)
    if frames:
        frame = plan(graph, blocks, arm.fuse, hits, frame=True)
        if prefixes:
            return frame_prefixes(graph, blocks, result, frame)
        return result, frame, from_stack(graph, blocks, result, frame)
    return result, list(blocks.values())


class GraphOffsetsTest(unittest.TestCase):
    def test_frame_from_source_before_rebase(self):
        # PUSH RBP, MOV RBP,RSP, replace RSP. Only the old proof is valid.
        stack, frame, direct = build(('554889e54889c4', (1,)), (SP+BP, ()), frames=True)
        self.assertFalse(stack.carry or frame.carry)
        self.assertEqual(direct, {(0, 1): 0})
        self.assertEqual(frame.ranges, {1: (0, 8)})
        self.assertIn('frame_proof', frame.slots[1, 1])
        self.assertFalse(frame.slots.keys() & stack.slots.keys())
        # Crossing the admitted high end by one byte needs a fresh grant.
        _, _, direct = build(('554889e5', (1,)), ('488b4501', ()), frames=True)
        self.assertFalse(direct)

    def test_lower_frame_prefix(self):
        def expand(*nodes):
            return build(*nodes, frames=True, prefixes=True)
        # A root may carry the pointer through a predecessor without a use.
        lower = ('488b45f0', ())
        self.assertEqual(expand(('90', (1,)), ('554889e5', (2,)), lower),
                         ({0: 16, 1: 16}, {(1, 2): 16}))
        for change in ('5d', '4088c5', '488b2e'):
            self.assertEqual(expand(('554889e5'+change, (1,)), lower), ({}, {}))
        # Crossing either the cap or the original upper bound is excluded.
        for disp in ('00fcffff', '01000000'):
            self.assertEqual(expand(('554889e5', (1,)), ('488b85'+disp, ())), ({}, {}))

    def test_restored_frames_do_not_inherit_authority(self):
        for change in ('5d', '4088c5', '6689c5', '89c5', '488b2e', 'c5fa2ce8'):
            with self.subTest(change=change):
                _, frame, direct = build((BP+change+BP, (1,)), (BP, ()), frames=True)
                self.assertFalse(frame.carry or direct)
                self.assertEqual(set(frame.slots), {(0, 0), (1, 0)})

    def test_frame_join_and_loop(self):
        _, frame, _ = build((BP, (1, 2)), ('4883ed08', (3,)), ('4883ed10', (3,)),
                            (BP, ()), roots=(0, 3), frames=True,
                            weights=[(0, 1, 50), (0, 2, 50), (1, 3, 8), (2, 3, 9)])
        # The incompatible arm has no use before its refresh.
        self.assertEqual(frame.carry, {(0, 2), (2, 3)})
        self.assertNotIn(1, frame.ranges)
        self.assertEqual(frame.ranges[0], (-16, 24))
        _, frame, _ = build((BP+'4883ed08', (1,)), (BP+'4883c508', (0,)), frames=True)
        self.assertEqual(frame.carry, {(0, 1), (1, 0)})
        self.assertEqual(frame.ranges, {0: (-8, 16), 1: (0, 16)})
        _, frame, _ = build((BP+'4883ed08', (0,)), frames=True)
        self.assertFalse(frame.carry)

    def test_frames_need_offset_mode(self):
        with self.assertRaisesRegex(ValueError, 'require graph offsets'):
            list(arm.emit({}, [], set(), frame_offsets=True))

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
