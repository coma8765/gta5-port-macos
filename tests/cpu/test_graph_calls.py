"""Synthetic proof and rejection cases for graph-local direct calls."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
from graph_calls import specialize
from graph_offsets import plan
from native_graph import Block, Graph, validate


def build(pointer='488d75f0', store='488906', extra=''):
    # Output is initially [rbp-16, rbp-8). The caller's pre-CALL RSP
    # is rbp-32. Two independent integer spills precede the output.
    def call(prefix, suffix):
        data = bytes.fromhex(prefix)
        return data.hex() + 'e8' + (128-len(data)-5).to_bytes(4, 'little').hex() + suffix

    main = call('554889e54883ec20' + pointer, '4883c4205dc3')
    wrapper = call('554889e54883ec20488945f8488b55f8', '4883c4205dc3')
    leaf = '48895424f8' + extra + '488b4424f8' + store + 'c3'
    rows = [dict(pc=0x100000+128*k, hex=data, retired=1)
            for k, data in enumerate([main, wrapper, leaf])]
    blocks, spans, observed = arm.inventory(rows, len(rows))
    connections = ((2,), (), (4,), (1,), (3,))
    nodes = []
    for (pc, seq), edges in zip(blocks.items(), connections, strict=True):
        last = seq[-1][0]
        nodes.append(Block(pc, len(seq), last.address+last.size-pc, last.mnemonic, edges))
    graph = Graph((0,), tuple(nodes))
    validate(graph, blocks, spans, [pc for pc, _ in spans], arm.continuations(blocks))
    return graph, blocks, spans, observed


class GraphCallsTest(unittest.TestCase):
    def candidate(self, **kwargs):
        graph, blocks, *_ = build(**kwargs)
        carry = plan(graph, blocks, arm.fuse).carry
        return '\n'.join(specialize(graph, blocks, 0, carry, lambda u, v: f'jump {u} {v}'))

    def test_guarded_trace(self):
        body = self.candidate()
        self.assertIn('left >= 14', body)
        self.assertEqual(body.count('record_entry'), 3)
        self.assertEqual(body.count('std::atomic_ref'), 3)
        self.assertEqual(body.count('std::memcpy(&target,'), 2)
        self.assertEqual(body.count('if (target != '), 2)
        self.assertEqual(body.count('m.stack_ram<true, false>'), 1)
        self.assertIn('jump 3 1', body)
        self.assertIn('++m.links->frames', body)

    def test_pointer_clobbers(self):
        for pointer in ('', '488d75f089ce', '488d75f04889c4', '488d75f04889ce',
                        '488d740df0', '488d75f040b601'):
            with self.subTest(pointer=pointer):
                self.assertFalse(self.candidate(pointer=pointer))

    def test_aliases_and_large_grants(self):
        for pointer in ('488d75d8', '488d75dc', '488d75d4', '488db500040000'):
            with self.subTest(pointer=pointer):
                self.assertFalse(self.candidate(pointer=pointer))
        # An alias of either return slot via a stack write must fail too.
        self.assertFalse(self.candidate(extra='48891424'))
        self.assertFalse(self.candidate(extra='89542404'))
        self.assertFalse(self.candidate(extra='4889542430'))
        self.assertFalse(self.candidate(store='488907'))

    def test_no_carried_proof(self):
        graph, blocks, *_ = build()
        carry = plan(graph, blocks, arm.fuse).carry
        for edge in [(0, 2), (2, 4), (4, 3)]:
            self.assertFalse(specialize(graph, blocks, 0, carry-{edge}, lambda *_: ''))

    def test_generation_is_optional(self):
        graph, blocks, spans, observed = build()

        def generate(**options):
            return '\n'.join(arm.emit(blocks, spans, observed, graphs=[graph], **options))

        default = generate(offsets={})
        self.assertEqual(default, generate(offsets={}, calls=False))
        self.assertNotEqual(default, generate(offsets={}, calls=True))
        with self.assertRaises(ValueError):
            generate(calls=True)


if __name__ == '__main__':
    unittest.main()
