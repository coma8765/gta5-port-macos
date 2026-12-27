"""Offline planner checks using synthetic x86 code only."""
from array import array
from dataclasses import replace
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
import graph_bank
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


class GraphTest(unittest.TestCase):
    def test_lazy_bank_join(self):
        # Only the fallthrough arm increments EAX. Either arm can fault
        # on the joined load before EBX is overwritten.
        blocks, spans = inventory([(0, '85c9 741c ffc0 eb38'),
                                   (32, 'eb0e'), (48, 'eb0e'), (64, '8b1e 41ffe2')])
        graph, = choose(blocks, spans, [0, 4, 64, None, 0, 32, 48, 64, None]*3)
        graph = replace(graph, roots=(0,))
        bank = graph_bank.plan(graph, blocks, arm.lower)
        self.assertEqual(bank.incoming, (0, 0, 0, 0, 1))
        self.assertEqual(bank.missing(1, 4), 0)
        self.assertEqual(bank.missing(3, 4), 1)
        self.assertEqual(bank.dirty(4), 9)

        def render(**options):
            return '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], **options))

        self.assertEqual(render(), render(lazy_bank=False))
        text = render(lazy_bank=True)
        self.assertNotIn('std::memcpy(regs, m.r', text)
        self.assertIn('{ regs[0] = m.r[0]; goto L4; }', text)
        self.assertIn('return save(0x100040ULL, 1);', text)
        self.assertIn('return save(0x100040ULL, 9, true);', text)
        self.assertNotIn('m.r[1] = regs[1]', text)
        blocks[BASE+4][0][1].append('m.r[4] = 0;')
        with self.assertRaisesRegex(ValueError, 'noncanonical graph register helper'):
            render(lazy_bank=True)

    def test_lazy_bank_loop_entries(self):
        # FP truncation writes EBP through a reference. PUSH reads RAX,
        # POP changes RDX, and both modify the implicit stack pointer.
        blocks, spans = inventory([(0, 'c5fa2cec eb00 50 5a ebf6')])
        graph, = choose(blocks, spans, [0, 6, 0, None]*3)
        graph = replace(graph, roots=(0, 1))
        bank = graph_bank.plan(graph, blocks, arm.lower)
        self.assertEqual(bank.writes, ((32, 32), (16, 20, 20)))
        self.assertEqual(bank.incoming, (52, 52))
        for k in graph.roots:
            self.assertEqual(bank.missing(None, k), 53)
            self.assertEqual(bank.missing(1-k, k), 0)
        for mode in ({}, {'stack': True}, {'offsets': {}, 'lazy_flags': True}):
            text = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], lazy_bank=True,
                                      edge_accounting=True, **mode))
            self.assertEqual(text.count('regs[4] = m.r[4];'), 2)
            self.assertNotIn('m.r[0] = regs[0];', text)
            self.assertIn('visits + 1, 52, true);', text)
        i, body, *_ = blocks[BASE][0]
        with self.assertRaisesRegex(ValueError, 'changed graph register operands'):
            bank.validate(i, body, body, 'm.ram<0>(regs[9] + 0x0ULL, 8)')
        with self.assertRaisesRegex(ValueError, 'unexpected graph register guard'):
            bank.validate(i, body, body, 'm.ram<0>(++regs[5], 8)')
        # A repeated write cannot be inferred from the cumulative mask.
        pop, lines, *_ = blocks[BASE+6][1]
        with self.assertRaisesRegex(ValueError, 'changed graph register operands'):
            bank.validate(pop, lines, [s for s in lines if 'm.r[4] +=' not in s], '')
        for raw in ('regs[n]', 'm.r[16]', 'alias = m.r'):
            with self.assertRaises(ValueError):
                graph_bank.refs(raw)

    def test_lazy_bank_cli(self):
        with TemporaryDirectory() as directory:
            folder = Path(directory)
            raw, trace, header = (folder / s for s in ('input', 'trace', 'output'))
            raw.write_bytes(bytes.fromhex('eb00ebfc'))
            trace.write_bytes(struct.pack('<QQQ', BASE, BASE+2, 0)*3)
            cmd = [sys.executable, '-B', arm.__file__, '--raw', raw, '--base', hex(BASE),
                   '--output', header, '--graph-lazy-bank']
            rejected = subprocess.run(cmd, text=True, capture_output=True)
            self.assertEqual(rejected.returncode, 2)
            self.assertIn('--graph-lazy-bank requires --graph-trace', rejected.stderr)
            self.assertFalse(header.exists())
            subprocess.run(cmd + ['--graph-trace', trace], check=True, capture_output=True)
            self.assertIn('publish_bank(dirty);', header.read_text())

    def test_independent_accounting_distances(self):
        # A long two-block arm and a shorter three-block arm reach a load
        # and indirect exit. A refusal of that load counts the admission.
        blocks, spans = inventory([(0, '85c9 741c ffc0 ffc0 ffc0 ffc0 eb32'),
                                   (32, 'eb0e'), (48, 'eb0e'), (64, '8b1e 41ffe2')])
        graph, = choose(blocks, spans, [0, 4, 64, None, 0, 32, 48, 64, None]*3)
        graph = replace(graph, roots=(0,))
        self.assertEqual(native_graph.distances(graph), ((0,0), (2,1), (2,1), (3,2), (4,2)))
        self.assertEqual(native_graph.distances(replace(graph, roots=(0,4)))[4], (0,0))

        def render(**options):
            return '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], **options))

        for mode in ({}, {'stack': True}, {'offsets': {}, 'lazy_flags': True}):
            original = render(**mode)
            self.assertEqual(original, render(**mode, edge_accounting=False))
            text = render(**mode, edge_accounting=True)
            self.assertNotIn('credit', original)
            self.assertEqual(text.count('if (credit <'), len(graph.nodes))
            self.assertEqual(text.count('std::atomic_ref(m.cancel)'), len(graph.nodes))
            self.assertNotIn('--left;', text)
            self.assertEqual(text.count('credit -= 3;'), 1)
            self.assertEqual(text.count('visits += 1;'), 1)
            self.assertIn('if (credit < 6)', text)
            self.assertIn('credit - 4, visits + 3, true);', text)
            self.assertIn('return save(target, credit - 6, visits + 3);', text)
        blocks[BASE+4][0][1].append('credit = 0;')
        with self.assertRaisesRegex(ValueError, 'noncanonical graph accounting helper'):
            render(edge_accounting=True)

    def test_accounting_cycles_and_unreachable(self):
        blocks, spans = inventory([(0, 'eb00 ebfc')])
        graph, = choose(blocks, spans, [0, 2, 0, None]*3)
        graph = replace(graph, roots=(0,))
        self.assertEqual(native_graph.distances(graph), ((0,0), (1,1)))
        text = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], edge_accounting=True))
        self.assertIn('credit -= 2; visits += 2; goto L0;', text)
        # A graph can omit a cold direct edge. A disconnected node has no
        # sound distance and must leave the entire graph in canonical mode.
        first, second = graph.nodes
        cold = replace(graph, nodes=(replace(first, successors=()), second))
        self.assertIsNone(native_graph.distances(cold))
        args = (blocks, spans, set(), None, [cold])
        self.assertEqual(list(arm.emit(*args)), list(arm.emit(*args, edge_accounting=True)))

    def test_accounting_cli(self):
        with TemporaryDirectory() as directory:
            folder = Path(directory)
            raw, trace, header = (folder / s for s in ('input', 'trace', 'output'))
            raw.write_bytes(bytes.fromhex('eb00ebfc'))
            trace.write_bytes(struct.pack('<QQQ', BASE, BASE+2, 0)*3)
            cmd = [sys.executable, '-B', arm.__file__, '--raw', raw, '--base', hex(BASE),
                   '--output', header, '--graph-edge-accounting']
            rejected = subprocess.run(cmd, text=True, capture_output=True)
            self.assertEqual(rejected.returncode, 2)
            self.assertIn('--graph-edge-accounting requires --graph-trace', rejected.stderr)
            self.assertFalse(header.exists())
            subprocess.run(cmd + ['--graph-trace', trace], check=True, capture_output=True)
            self.assertIn('uint64_t credit = m.left, visits = 0;', header.read_text())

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

    def test_lazy_branches(self):
        # Only fallthrough stays in the graph. The taken edge leaves
        # immediately and must publish the deferred flags.
        for op, jcc, test in (
                ('38d0', '72', 'flag_a < flag_b'),
                ('6639d0', '7f', '!(int16_t(flag_a) <= int16_t(flag_b))'),
                ('29d0', '7c', 'int32_t(flag_a) < int32_t(flag_b)'),
                ('4883f8ff', '76', 'flag_a <= flag_b'),
                ('00d0', '75', '!(uint8_t(flag_a + flag_b) == 0)'),
                ('85d0', '79', '!(int32_t(flag_a) < 0)'),
                ('09d0', '74', 'flag_a == 0'),
                ('21d0', '75', '!(flag_a == 0)'),
                ('4831d0', '7e', 'int64_t(flag_a) <= 0')):
            with self.subTest(op=op):
                after = len(bytes.fromhex(op))+2
                blocks, spans = inventory([(0, op+jcc+'20 31c0 c3')])
                graph, = choose(blocks, spans, [0, after, None]*3)
                lines = list(arm.emit(blocks, spans, {BASE+after-2}, graphs=[graph], lazy_flags=True))
                edge = next(line for line in lines if f'if ({test})' in line)
                self.assertIn('integer::', edge)
                self.assertIn('save(', edge)
                self.assertIn('& mask(bits)', '\n'.join(lines))

    def test_lazy_barriers(self):
        # Partial or conditional writes, flag consumers, floating compare
        # and an unsupported branch all retain ordinary emission.
        for jcc, prefix in (('75', 'ffc0'), ('75', 'd3e0'), ('75', '11d0'),
                            ('75', '0f94c0'), ('75', '0f45c1'), ('75', 'c5f82ec1'),
                            ('7a', '90')):
            with self.subTest(prefix=prefix):
                blocks, spans = inventory([(0, '39d0'+jcc+'20 '+prefix+' 31c0 c3')])
                graph, = choose(blocks, spans, [0, 4, None]*3)
                args = blocks, spans, set(), None, [graph]
                self.assertEqual(list(arm.emit(*args)), list(arm.emit(*args, lazy_flags=True)))

    def test_lazy_changed_lowering(self):
        blocks, spans = inventory([(0, '39d0 7520 90 31c0 c3')])
        graph, = choose(blocks, spans, [0, 4, None]*3)
        args = blocks, spans, set(), None, [graph]
        # A new flag reference in a normally transparent instruction
        # disables the edge. A fault after a producer is unsupported.
        blocks[BASE+4][0][1].append('m.flags |= 1;')
        self.assertEqual(list(arm.emit(*args)), list(arm.emit(*args, lazy_flags=True)))
        blocks[BASE][0][1].append('return;')
        with self.assertRaisesRegex(ValueError, 'unexpected graph flag producer'):
            list(arm.emit(*args, lazy_flags=True))

    def test_lazy_noncanonical_helpers(self):
        # The decoded bytes and graph edges still match for every case.
        # Only the previously lowered body has changed.
        for mutation in ('wrong operation', 'extra flag write', 'unknown MOV helper', 'overwrite'):
            with self.subTest(mutation=mutation):
                blocks, spans = inventory([(0, '39d0 7520 8b0b 31c0 c3')])
                graph, = choose(blocks, spans, [0, 4, None]*3)
                source = blocks[BASE][0][1]
                if mutation == 'wrong operation':
                    source[0] = source[0].replace(', 32, 1)', ', 32, 0)')
                elif mutation == 'extra flag write':
                    source.append('m.flags |= 1;')
                elif mutation == 'unknown MOV helper':
                    blocks[BASE+4][0][1].append('unknown_helper(m);')
                else:
                    blocks[BASE+4][1][1].append('m.flags |= 1;')
                with self.assertRaisesRegex(ValueError, 'noncanonical graph flag helper'):
                    list(arm.emit(blocks, spans, set(), graphs=[graph], lazy_flags=True))

    def test_lazy_mixed_join(self):
        # CMP, TEST, eager JMP, and external entry join before a load,
        # a second faultable CMP and a store after the overwrite.
        blocks, spans = inventory([(0, '39d0 741c 85d2 7418 eb16'), (32, '8b0b 3903 890a c3')])
        graph, = choose(blocks, spans, [0, 32, None, 0, 4, 32, None, 0, 4, 8, 32, None]*3)
        text = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], lazy_flags=True))
        for tag in (0, 1, 2):
            self.assertIn(f'flag_tag = {tag}; goto L3;', text)
        join = text.split('L3: {')[1].split('\n}')[0]
        self.assertEqual(join.count('m.read('), 3)  # Load, CMP, RET.
        for line in join.splitlines():
            if 'if (left' in line or 'm.cancel' in line or 'uint64_t value; if (!m.read(' in line:
                self.assertIn('if (flag_tag == 1) integer::add', line)
                self.assertIn('if (flag_tag == 2) integer::logic', line)
                self.assertNotIn('[[clang::always_inline]]', line)
        self.assertNotIn('flag_tag', next(line for line in join.splitlines() if 'm.write(' in line))

    def test_lazy_backedge(self):
        # The backedge reaches a root. A miss in the stack proof, a
        # budget cut or cancellation preserves flags only on reentry.
        blocks, spans = inventory([(0, '488b0424 83e901 75f7 31c0 c3')])
        graph, = choose(blocks, spans, [0, 0, 9, None]*3)
        graph = replace(graph, roots=(0,))
        text = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], offsets={}, lazy_flags=True))
        self.assertIn('if (!proof)', text)
        for line in text.split('L1: {')[0].splitlines():
            if 'if (!proof)' in line or 'if (left' in line or 'm.cancel' in line:
                self.assertIn('if (flag_tag == 1) integer::add', line)
        self.assertIn('flag_tag = 1;', text)
        # Fallthrough is a single-predecessor, non-root destination.
        self.assertIn('integer::add(flags, flag_a, flag_b, 32, 1); return save(', text.split('L1: {')[1])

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
