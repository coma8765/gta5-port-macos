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
import graph_scalar
import graph_state
import graph_flag_flow
import native_graph
import native_graph_emit

BASE = 0x100000


def inventory(images):
    rows = [dict(pc=BASE+offset, hex=bytes.fromhex(raw).hex(), retired=1)
            for offset, raw in images]
    return arm.inventory(rows, len(rows))[:2]


def choose(blocks, spans, offsets, *, weights=None):
    words = array('Q', (0 if p is None else BASE+p for p in offsets))
    return native_graph.select(blocks, spans, words, arm.continuations(blocks), weights=weights)


class GraphTest(unittest.TestCase):
    def test_empty_fixed_page_plan(self):
        blocks, spans = inventory([(0, 'c3')])
        header = '\n'.join(arm.emit(blocks, spans, set(blocks)))
        self.assertIn('std::array<uint64_t, 0> fixed_read_pages{};', header)
        self.assertNotIn('m.fixed_read<', header)

    def test_fixed_page_ranking(self):
        # Nine distinct readable shapes compete for eight pages. Rank
        # by trace weight, break ties by address and ignore a crossing.
        pages = [BASE + (k + 1)*4096 for k in range(9)]
        rows = []
        for k, addr in enumerate([*pages, pages[0]+8, pages[1]+4095]):
            disp = addr - (BASE + 16*k + 6)
            rows.append((16*k, '8b05' + disp.to_bytes(4, 'little', signed=True).hex()))
        blocks, _ = inventory(rows)
        nodes = tuple(native_graph.Block(pc, 1, 6, 'direct', ()) for pc in blocks)
        graph = native_graph.Graph((0,), nodes)
        self.assertEqual(native_graph_emit.fixed_pages([graph], blocks, {}), pages[:8])
        hits = {(BASE + 8*16, BASE + 10*16): 100}
        self.assertEqual(native_graph_emit.fixed_pages([graph], blocks, hits), [pages[-1], *pages[:7]])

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

    def test_ordinary_pair(self):
        # MOV and ADD feed both the zero-extended RAX and the carry branch.
        blocks, spans = inventory([(0, '89f8 83c001 eb19'), (32, '4889c2 721b')])
        edge = BASE, BASE+32
        self.assertEqual(native_graph.pairs(blocks, {edge: 1}, [], {}), [])
        pair, = native_graph.pairs(blocks, {edge: 2}, [], {})
        self.assertEqual(pair, native_graph.Graph((0,), (
            native_graph.Block(BASE, 3, 7, 'direct', (1,)),
            native_graph.Block(BASE+32, 2, 5, 'branch', ()))))
        native_graph.validate(pair, blocks, spans, [pc for pc, _ in spans], {})
        self.assertEqual(native_graph.pairs(blocks, {edge: 9}, [pair], {}), [])

    def test_skip_unprofitable_pair(self):
        blocks, spans = inventory([(0, '89f8 eb00 89c2 eb00 89d1'), (32, '89f8 eb00 89c2')])
        weights = {(BASE, BASE+4): 9, (BASE+4, BASE+8): 8, (BASE+32, BASE+36): 7}

        def render(skip):
            return '\n'.join(arm.emit(blocks, spans, set(), offsets=weights, state_transfer=True,
                                      skip_pairs=skip))

        text = render([1])
        self.assertNotIn(f'void graph{BASE}(', text)
        self.assertNotIn(f'void graph{BASE+4}(', text)
        self.assertIn(f'void graph{BASE+32}(', text)
        self.assertEqual(render([1, 2]), '\n'.join(arm.emit(blocks, spans, set(), offsets=weights)))
        with self.assertRaisesRegex(ValueError, 'unknown state transfer pair'):
            # Invalid CLI options must fail before opening the output file.
            arm.emit(blocks, spans, set(), offsets=weights, state_transfer=True, skip_pairs=[3])

    def test_transfer_live_and_recovery_masks(self):
        # B overwrites EAX. A's result remains observable at B's guard.
        # BL needs its old high bytes, ECX does not.
        blocks, spans = inventory([(0, '89f8 eb00 89f0 88d3 89c1')])
        graph, = choose(blocks, spans, [0, 4, None]*3)
        bank = graph_state.Bank(replace(graph, roots=(0,)), blocks, {}, None)
        self.assertEqual(bank.live[1], (1 << 6) | (1 << 2) | (1 << 3))
        self.assertEqual(bank.live[0], bank.live[1] | (1 << 7))
        self.assertEqual(bank.mask(0, 0), 0)
        self.assertEqual(bank.mask(1, 0), 1)
        self.assertEqual(bank.mask(1, 2), 9)
        self.assertEqual(bank.mask(1, 3), 11)
        self.assertEqual(bank.edge(0, 1, 'go'), 'go')
        self.assertIn('regs[0] = m.r[0];', bank.edge(None, 1, 'go'))

    def test_transfer_binding(self):
        blocks, spans = inventory([(0, '8b0424 eb00 89c1')])
        graph, = choose(blocks, spans, [0, 5, None]*3)

        def stale(i, operand=None):
            body, out, cc = arm.lower(i, operand)
            if operand:
                body.append('opaque(m);')
            return body, out, cc

        def guard(seq, resume):
            guards, operands = arm.bind(seq, resume)
            if guards:
                guards[0] = 'window0', 'm.ram<false>(regs[15], 4)'
            return guards, operands

        for bind, lower in ((arm.bind, stale), (guard, arm.lower)):
            with self.assertRaisesRegex(ValueError, 'changed graph register'):
                list(native_graph_emit.emit(graph, blocks, bind, lower, arm.fuse, state_transfer=True))
        with self.assertRaisesRegex(ValueError, 'requires graph offsets'):
            list(arm.emit(blocks, spans, set(), graphs=[graph], state_transfer=True))

    def test_transfer_vector_lanes(self):
        blocks, spans = inventory([(0, 'c57a1006 eb00 c5f828c1 c57a1107 c5f251cb')])
        graph, = choose(blocks, spans, [0, 6, None]*3)
        graph = replace(graph, roots=(0,))
        # A disjoint XMM copy can run while XMM8 is pending.
        self.assertIsNone(graph_scalar.plan(graph, blocks, {}).reg)
        self.assertEqual(graph_scalar.plan(graph, blocks, {}, transfer=True).reg, 8)
        copy, store, legacy = blocks[BASE+6]
        lanes = graph_scalar.lanes
        self.assertEqual(graph_state.effects(*copy), (lanes(1, 4), lanes(0)))
        self.assertEqual(graph_state.effects(*store)[0], lanes(8, 1) | (1 << 7))
        self.assertEqual(graph_state.effects(*legacy)[1], lanes(1, 1))
        self.assertEqual(graph_state.effects(*blocks[BASE][0])[1], lanes(8))

    def test_pair_call_checks(self):
        blocks, _ = inventory([(0, '89f8 e805000000 89c3'), (12, '89c2')])
        # The continuation and a missing block are never CALL edges.
        weights = {(BASE, BASE+7): 99, (BASE, BASE+40): 98, (BASE, BASE+12): 2}
        pair, = native_graph.pairs(blocks, weights, [], {})
        self.assertEqual([node.pc for node in pair.nodes], [BASE, BASE+12])
        self.assertEqual(pair.nodes[0].kind, 'call')
        predicted = {BASE+20: set(range(BASE+7, BASE+12))}
        self.assertEqual(native_graph.pairs(blocks, weights, [], predicted), [])

    def test_pair_declines(self):
        for raw in (
                '89f8 eb00 89d0',                 # RAX overwritten before use
                '89f8 eb00 89c2 c3',              # RET
                '89f8 eb00 89c2 ffe0',            # indirect
                '89f8 eb00 f7f1',                 # division helper
                '8b07 eb00 8906',                 # multiple checked accesses
                '89f8 89f3 89d1 4589c8 eb00 89c1',  # eight registers
                '89f8 eb00 ' + '90 '*10 + '89c2'):  # too many steps
            with self.subTest(raw=raw):
                blocks, _ = inventory([(0, raw)])
                a, b = blocks
                self.assertEqual(native_graph.pairs(blocks, {(a, b): 20}, [], {}), [])

    def test_pair_bound_and_order(self):
        # Each triad has two profitable edges sharing the middle block.
        blocks, _ = inventory([(k*32, '89f8 eb00 89c2 eb00 89d1') for k in range(20)])
        weights = {}
        for k in range(20):
            pc = BASE+k*32
            weights[pc, pc+4] = 2*k+2
            weights[pc+4, pc+8] = 2*k+3
        selected = native_graph.pairs(blocks, weights, [], {})
        self.assertEqual([g.nodes[0].pc for g in selected], [BASE+k*32+4 for k in range(19, 3, -1)])
        self.assertEqual(selected, native_graph.pairs(blocks, dict(reversed(weights.items())), [], {}))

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
                self.assertEqual(list(arm.emit(*args)), list(arm.emit(*args, flag_flow=True)))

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

    def test_flow_transparent_join(self):
        # The entry at the first load may supply concrete flags. The
        # branch arms supply different recipes, plus concrete flags after INC.
        blocks, spans = inventory([(0, '39d0 741c 85d2 7418 ffc1 eb14'),
                                   (32, '8b1e eb1c'), (64, '8907 eb1c'), (96, '3b06 c3')])
        path = [0, 32, 64, 96, None, 0, 4, 32, 64, 96, None, 0, 4, 8, 32, 64, 96, None]
        graph, = choose(blocks, spans, path*3)
        graph = replace(graph, roots=(0, 3))
        plan = graph_flag_flow.Flow(graph, blocks)
        for k in (3, 4, 5):
            self.assertEqual(len(plan.incoming[k]), 3)
            self.assertIn(None, plan.incoming[k])
        text = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], flag_flow=True))
        for k in (3, 4):
            body = text.split(f'L{k}: {{')[1].split('\n}')[0]
            for line in body.splitlines():
                if any(key in line for key in ('if (left', 'm.cancel', 'm.read(', 'm.write(')):
                    self.assertIn('if (flag_tag == 1)', line)
                    self.assertIn('if (flag_tag == 2)', line)
            self.assertNotIn('flag_tag = ', body)
        self.assertIn('flag_tag = 0; goto L3;', text)

    def test_flow_call_and_return(self):
        blocks, spans = inventory([(0, '4883ec08 8906 e835000000 4883c408 83e901 75ec'),
                                   (64, '4c8907 eb1b'), (96, '8b1e eb1c'), (128, 'c3')])
        graph, = choose(blocks, spans, [0, 64, 96, 128, 11]*4)
        graph = replace(graph, roots=(0, 1))
        args = blocks, spans, set(), None, [graph]
        text = '\n'.join(arm.emit(*args, flag_flow=True, offsets={}, edge_accounting=True))
        self.assertEqual(text, '\n'.join(arm.emit(*args, flag_flow=True, lazy_flags=True,
                                                offsets={}, edge_accounting=True)))
        recovery = 'integer::add(flags, flag_a, flag_b, 64, 1);'
        for k in (2, 3, 4):
            body = text.split(f'L{k}: {{')[1].split('\n}')[0]
            self.assertIn(recovery, next(l for l in body.splitlines() if 'm.cancel' in l))
            self.assertIn(recovery, next(l for l in body.splitlines() if 'if (credit <' in l))
        self.assertIn(recovery + ' return save(target, ', body)
        self.assertIn(recovery, next(l for l in body.splitlines() if 'm.memory.text(target)' in l))
        self.assertIn('target == 0x10000bULL', body)
        self.assertIn('flag_tag = 1;', body)
        for off in (0, 11, 64, 96, 128):
            original = blocks[BASE+off][0][1]
            original.append('stale_helper(m);')
            with self.assertRaisesRegex(ValueError, 'noncanonical graph flag helper'):
                list(arm.emit(*args, flag_flow=True))
            original.pop()

    def test_flow_rebound_observer(self):
        blocks, spans = inventory([(0, '39d0 8b0424 eb19'), (32, '31c0 c3')])
        graph, = choose(blocks, spans, [0, 32, None]*3)

        def stale(i, operand=None):
            body, out, cc = arm.lower(i, operand)
            if operand and i.mnemonic == 'mov':
                body.append('m.flags |= 1;')
            return body, out, cc

        with self.assertRaisesRegex(ValueError, 'changed graph flag flow'):
            list(native_graph_emit.emit(graph, blocks, arm.bind, stale, arm.fuse, flag_flow=True))

    def test_flow_cycle_without_overwrite(self):
        blocks, spans = inventory([(0, '39d0 eb1c'), (32, '90 eb0d'), (48, '90 ebed')])
        graph, = choose(blocks, spans, [0, 32, 48, 32, 48, None]*3)
        plan = graph_flag_flow.Flow(graph, blocks)
        self.assertFalse(plan.writers)
        self.assertEqual(plan.accepts, {0})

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
