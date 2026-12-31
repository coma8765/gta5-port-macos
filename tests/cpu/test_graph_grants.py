"""Synthetic CFGs for the optional ARM stack grant pass."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
from graph_grants import grants, bind_node
from native_graph import Block, Graph

SP = '488b0424'
BP = '488b4500'


def plan(*nodes, roots=(0,)):
    blocks = {}
    vertices = []
    for index, (code, successors) in enumerate(nodes):
        pc = 0x100000 + 256*index
        raw = bytes.fromhex(code)
        seq = [(i, *arm.lower(i)) for i in arm.decoder.disasm(raw, pc)]
        assert sum(i.size for i, *_ in seq) == len(raw)
        blocks[pc] = seq
        vertices.append(Block(pc, len(seq), len(raw), '', successors))
    graph = Graph(roots, tuple(vertices))
    probes, slots = grants(graph, blocks, arm.fuse)
    return probes, slots, list(blocks.values())


def bind(index, seq, slots):
    return bind_node(index, seq, slots, arm.bind, arm.fuse)


class GraphGrantsTest(unittest.TestCase):
    def test_block_stack_ranges(self):
        # Revisit a covered subrange after an outlier forced another check.
        _, _, (seq,) = plan(('48894500 488b9500100000 8b4d04', ()))
        guards, refs = arm.bind(seq, 'false')
        self.assertEqual(set(guards), {0, 1})
        self.assertIn('window0, 4, 4, 1)', refs[2])
        # A later group must fit in full, including its final store.
        for suffix in ('8b4d04 8b5508', '8b4d04 895500'):
            _, _, (seq,) = plan((BP + '4889ea' + suffix, ()))
            guards, refs = arm.bind(seq, 'false')
            self.assertEqual(set(guards), {0, 2})
            self.assertIn('window2', refs[2])
            self.assertIn('window2', refs[3])

    def test_block_stack_lifetime(self):
        for base, read, writes in (
                (SP, '4889e2', ('40b401', '6689c4', '89c4', '4889c4', '5c', '4883ec08')),
                (BP, '4889ea', ('40b501', '6689c5', '89c5', '4889e5', '5d', '4883c508'))):
            for change in ('', *writes):
                with self.subTest(base=base, change=change):
                    _, _, (seq,) = plan((base + read + change + base, ()))
                    guards, refs = arm.bind(seq, 'false')
                    self.assertEqual('window0' in refs[len(seq)-1], not change)
        # Reading a non-stack base still ends ordinary grouping.
        _, _, (seq,) = plan(('488b07 4889fa 488b0f', ()))
        self.assertFalse(arm.fuse(seq))

    def test_pop_rsp_forgets_entry_stack(self):
        probes, slots, _ = plan((SP+'5c', (1,)), (SP, (2,)), (SP, ()))
        self.assertEqual((probes, slots), ([], {}))

    def test_diamond(self):
        for adjust, agreed in [('4883ec08', True), ('4883c4f8', True),
                                ('4883ec10', False), ('89c4', False)]:
            with self.subTest(adjust=adjust):
                _, slots, _ = plan((SP+BP, (1, 2)), ('50', (3,)), (adjust, (3,)),
                                   (SP+BP, (4,)), (SP, ()))
                self.assertEqual((3, 0) in slots, agreed)
                self.assertEqual((4, 0) in slots, agreed)
                self.assertIn('entry5', slots[3, 1])
                if agreed:
                    self.assertIn(arm.literal(-8), slots[3, 0])

    def test_loop(self):
        for back, stable in [('58', True), ('90', False), ('4889c4', False)]:
            with self.subTest(back=back):
                _, slots, _ = plan(('50', (1,)), (SP+BP, (2,)), (back+BP, (0,)))
                self.assertEqual((0, 0) in slots, stable)
                self.assertEqual((1, 0) in slots, stable)
                self.assertIn((2, 1), slots)

    def test_roots_and_unreachable(self):
        # Entering the callee directly and through CALL gives different SP
        # offsets. A disconnected component cannot influence this proof.
        nodes = (('e800000000', (1,)), (SP+'c3', ()), ('4889c4'+SP, (1,)))
        _, slots, _ = plan(*nodes)
        self.assertEqual(set(slots), {(0, 0), (1, 0), (1, 1)})
        self.assertEqual(plan(*nodes, roots=(0, 1))[:2], ([], {}))

    def test_writes(self):
        for op in ('40b401', '6689c4', '89c4', '4889c4', 'c4e1fa2ce0', 'c5fa2ce0'):
            with self.subTest(op=op):
                _, slots, seqs = plan((SP+SP+op, (1,)), (SP+SP, ()))
                self.assertEqual(set(slots), {(0, 0), (0, 1)})
                guards, refs = bind(1, seqs[1], slots)
                self.assertIn('regs[4]', guards[0][1])
                self.assertIn('window0', refs[1])

    def test_stack_alias_and_implicit_writes(self):
        # PUSH RBP, MOV RBP,RSP, load, POP RBP, load through unknown BP.
        probes, slots, seqs = plan(('554889e5', (1,)), (BP+'5d'+BP, ()))
        self.assertEqual(probes, [('proof4', 'm.stack_ram<true, 0>(m.r[4] + ' +
                                   arm.literal(-8) + ', 8)')])
        self.assertEqual(slots[1, 0], slots[1, 1])
        guards, refs = bind(1, seqs[1], slots)
        self.assertEqual(set(guards), {2})
        self.assertIn('regs[5]', refs[2])

    def test_small_groups_and_singles(self):
        # A 4 KiB outlier must not suppress the two small stack ranges.
        probes, slots, seqs = plan((SP+'488b842400100000', (1,)), ('c5f828442410', ()))
        self.assertEqual(probes, [('proof4', 'm.stack_ram<true, 0>(m.r[4] + 0x0ULL, 32)')])
        self.assertEqual(set(slots), {(0, 0), (1, 0)})
        self.assertFalse(bind(1, seqs[1], slots)[0])
        self.assertIn(', 16, 16, true)', slots[1, 0])
        self.assertEqual(set(bind(0, seqs[0], slots)[0]), {1})

    def test_no_split(self):
        _, slots, seqs = plan((SP+SP, ()))
        del slots[0, 0]
        self.assertEqual(bind(0, seqs[0], slots), arm.bind(seqs[0], 'false'))
        guards, refs = bind(0, seqs[0], {},)
        self.assertIn('window0', refs[0])
        self.assertIn('regs[4]', guards[0][1])

    def test_dual_memory_operands(self):
        # PUSH [RSP] shifts SP but its two different operands must stay live.
        _, slots, seqs = plan((SP+'ff3424'+SP+'ff1424', ()))
        self.assertEqual(set(slots), {(0, 0), (0, 2)})
        self.assertIn(arm.literal(-8), slots[0, 2])
        self.assertEqual(set(bind(0, seqs[0], slots)[1]), {0, 2})


if __name__ == '__main__':
    unittest.main()
