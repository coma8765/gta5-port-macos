"""Offline planner checks using synthetic x86 code only."""
from array import array
from dataclasses import replace
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
import graph_scalar
import graph_state
import graph_flag_flow
import graph_offsets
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
    def static_plan(self, blocks, spans, entry, policy='structural'):
        returns = arm.continuations(blocks)
        with patch('native_region.trace_words', side_effect=AssertionError('static trace access')):
            graphs = native_graph.select_static(blocks, spans, returns, entry, policy=policy)
            backwards = dict(reversed(blocks.items()))
            self.assertEqual(graphs, native_graph.select_static(
                backwards, spans, arm.continuations(backwards), entry, policy=policy))
        self.assertLessEqual(len(graphs), 12)
        self.assertIn(entry, [graphs[0].nodes[k].pc for k in graphs[0].roots])
        starts = [pc for pc, _ in spans]
        seen = set()
        for graph in graphs:
            native_graph.validate(graph, blocks, spans, starts, returns)
            self.assertIsNotNone(native_graph.distances(graph))
            members = {n.pc for n in graph.nodes}
            self.assertTrue(seen.isdisjoint(members))
            seen.update(members)
        return graphs

    def test_static_cycle_budget(self):
        # Repeat past the proposal cutoff with the cycle first and last.
        # Connectivity alone ranks all chains above the independent loop.
        for count in (12, 60):
            for cycle in (0, (count+1)*32):
                with self.subTest(count=count, cycle=cycle):
                    images = [(k*32, 'eb00'*8 + 'ffe0') for k in range(1, count+1)]
                    blocks, spans = inventory(images + [(cycle, 'eb0e'), (cycle+16, 'ebee')])
                    graphs = self.static_plan(blocks, spans, BASE+count*32)
                    self.assertEqual(len(graphs), 12)
                    self.assertEqual(len(graphs[0].nodes), 9)
                    loop, = [g for g in graphs if g.nodes[0].pc == BASE+cycle]
                    self.assertEqual([(n.pc-BASE, n.successors) for n in loop.nodes],
                                     [(cycle, (1,)), (cycle+16, (0,))])

    def test_static_pruning_before_cutoff(self):
        # Seventeen independent jumps compete for eight roots. After
        # dropping unreachable predecessors every nine-edge chain wins.
        images = [(k*32, 'eb00'*9 + 'ffe0') for k in range(12)]
        images += [(k, 'e9' + struct.pack('<i', 768-k-5).hex()) for k in range(512, 648, 8)]
        blocks, spans = inventory(images + [(768, 'ffe0')])
        graphs = self.static_plan(blocks, spans, BASE, 'pruned')
        self.assertEqual({n.pc for g in graphs for n in g.nodes},
                         {pc for pc in blocks if pc < BASE+512})

    def test_static_register_reuse(self):
        # Same size and topology. Only the last chain consumes the EAX
        # produced by its predecessor, instead of the incoming EDX.
        images = [(k*16, '89f8 eb00 89d1 eb00 41ffe2') for k in range(12)]
        blocks, spans = inventory(images + [(192, '89f8 eb00 89c1 eb00 41ffe2')])
        pruned = self.static_plan(blocks, spans, BASE, 'pruned')
        ranked = self.static_plan(blocks, spans, BASE)
        self.assertNotIn(BASE+192, [g.nodes[0].pc for g in pruned])
        self.assertIn(BASE+192, [g.nodes[0].pc for g in ranked])

    def test_static_cycle_edges_and_gaps(self):
        from native_graph_fixture import static_cycles
        blocks, spans = inventory(static_cycles())
        graphs = self.static_plan(blocks, spans, BASE+160)
        self.assertEqual({n.pc-BASE: tuple(g.nodes[k].pc-BASE for k in n.successors)
                          for g in graphs for n in g.nodes},
                         {160: (164, 168), 164: (168,), 168: (164,),
                          192: (196,), 196: (196, 200), 200: (192,)})
        # Reject a forged fallthrough that skips the checked gap.
        i, body, _, cc = blocks[BASE+168][-1]
        blocks[BASE+168][-1] = i, body, [BASE+164, BASE+192], cc
        with self.assertRaisesRegex(ValueError, 'inconsistent graph terminator'):
            native_graph.select_static(blocks, spans, {}, BASE+160, policy='structural')

    def test_static_cut_return_ingress(self):
        # The first continuation jumps to the fifth. The latter survives
        # pruning but its cut RET edge must still count as external ingress.
        images = [(128, 'c3')]
        for pc in range(0, 80, 16):
            tail = 'eb3e' if pc == 0 else 'ffe0'
            images.append((pc, 'e8' + struct.pack('<i', 128-pc-5).hex() + tail))
        blocks, spans = inventory(images)
        for policy in ('pruned', 'structural'):
            graph, = self.static_plan(blocks, spans, BASE, policy)
            self.assertIn(BASE+69, [graph.nodes[k].pc for k in graph.roots])
            ret, = [n for n in graph.nodes if n.kind == 'ret']
            self.assertEqual([graph.nodes[k].pc-BASE for k in ret.successors], [5, 21, 37, 53])

    def test_static_dispatch_after_pruning(self):
        from native_graph_fixture import static_loop
        blocks, spans = inventory(static_loop())

        def entries(plans):
            text = '\n'.join(arm.emit(blocks, spans, set(), graphs=plans, resume_all=True))
            return text.split('static constexpr Entry entries[] = {')[1]

        for policy in ('pruned', 'structural'):
            graph, = self.static_plan(blocks, spans, BASE+101, policy)
            self.assertEqual(len(graph.roots), 8)
            self.assertIn(BASE+117, [graph.nodes[k].pc for k in graph.roots])
            ret, = [n for n in graph.nodes if n.kind == 'ret']
            self.assertEqual(len(ret.successors), 4)
            self.assertLess(len(graph.nodes), len(blocks))
            # Every discarded caller and continuation remains dispatchable.
            self.assertEqual(entries([graph]), entries([]))
            with self.assertRaisesRegex(ValueError, 'duplicate graph entry'):
                entries([graph, graph])

    def test_static_self_loop(self):
        from native_owner import LOOP
        blocks, spans = inventory([(0, LOOP.hex())])
        graph, = native_graph.select_static(blocks, spans, arm.continuations(blocks), BASE)
        self.assertEqual(self.static_plan(blocks, spans, BASE), [graph])
        self.assertEqual(graph, native_graph.Graph((0,), (
            native_graph.Block(BASE, 4, 10, 'branch', (0,)),)))
        text = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], offsets={},
                                  flag_flow=True, edge_accounting=True))
        self.assertIn(f'return graph{BASE}(m);', text)
        self.assertIn('if (credit < 4)', text)
        self.assertIn('std::atomic_ref(m.cancel)', text)
        self.assertIn('credit -= 4; visits += 1; goto L0;', text)
        # The trained planner still rejects singleton graphs and counts
        # only measured transitions, including cutoff markers.
        weights = {}
        self.assertEqual(choose(blocks, spans, [0, 0, None, 0, 0], weights=weights), [])
        self.assertEqual(weights, {(BASE, BASE): 2})
        with self.assertRaisesRegex(ValueError, 'unvalidated graph bytes'):
            native_graph.select_static(blocks, [(BASE, bytes(len(LOOP)))], {}, BASE)

    def test_static_edges(self):
        # A direct CALL enters its target. Only the checked RET can take
        # the continuation. Conditional arms end at an indirect side exit.
        blocks, spans = inventory([(0, 'e803000000 ffc0 c3 ffc2 c3'),
                                   (32, '7502 eb02 eb00 ffe0')])
        def plan(b):
            return native_graph.select_static(b, spans, arm.continuations(b), BASE)
        call, branch = plan(blocks)
        self.assertEqual(plan(dict(reversed(blocks.items()))), [call, branch])
        self.assertEqual(call.roots, (0,))
        self.assertEqual([n.successors for n in call.nodes], [(2,), (), (1,)])
        self.assertEqual([n.successors for n in branch.nodes], [(1, 2), (3,), (3,), ()])
        self.assertEqual(branch.nodes[-1].kind, 'indirect')
        i, body, _, cc = blocks[BASE][0]
        blocks[BASE][0] = i, body, [BASE+5, BASE+8], cc
        with self.assertRaisesRegex(ValueError, 'inconsistent graph terminator'):
            plan(blocks)

    def test_static_loop_after_truncated_returns(self):
        # The first four calls keep their checked returns. Later continuations
        # compete for ingress with calls, but only the last leads to a loop.
        from native_graph_fixture import static_loop
        blocks, spans = inventory(static_loop())
        returns = arm.continuations(blocks)
        graph, = native_graph.select_static(blocks, spans, returns, BASE)
        self.assertEqual(sum(len(n.successors) for n in graph.nodes), 14)
        self.assertEqual([graph.nodes[k].pc-BASE for k in graph.roots],
                         [0, 16, 32, 48, 64, 80, 96, 117])

        self.assertEqual(native_graph.select_static(
            dict(reversed(blocks.items())), spans, returns, BASE), [graph])
        # Pin even a zero-gain entry without admitting it as a fifth RET edge.
        pinned, = native_graph.select_static(blocks, spans, returns, BASE+101)
        self.assertIn(BASE+101, [pinned.nodes[k].pc for k in pinned.roots])
        ret, = [n for n in pinned.nodes if n.kind == 'ret']
        self.assertEqual([pinned.nodes[k].pc-BASE for k in ret.successors], [5, 21, 37, 53])
        with self.assertRaisesRegex(ValueError, 'invalid graph edge'):
            native_graph.validate(graph, blocks, spans, [pc for pc, _ in spans], {})

        # Trained roots still follow observed calls across explicit trace gaps.
        path = [112, 128, 117, None]*3
        trained, = choose(blocks, spans, path)
        self.assertEqual([n.pc-BASE for n in trained.nodes], [112, 117, 128])
        self.assertEqual([n.successors for n in trained.nodes], [(2,), (), (1,)])

    def test_static_boundaries(self):
        # A partition boundary inside the ring is also an external entry.
        ring = 'eb00'*71 + 'e9' + (-147).to_bytes(4, 'little', signed=True).hex()
        blocks, spans = inventory([(0, ring)])
        entry = BASE+140
        graphs = native_graph.select_static(blocks, spans, {}, entry)
        self.assertEqual(self.static_plan(blocks, spans, entry), graphs)
        self.assertEqual(len(graphs), 2)
        roots = [{g.nodes[k].pc for k in g.roots} for g in graphs]
        self.assertIn(entry, roots[0])
        self.assertEqual({n.pc for g in graphs for n in g.nodes}, set(blocks))
        for graph, ingress in zip(graphs, roots):
            members = {n.pc for n in graph.nodes}
            self.assertLessEqual(len(members), native_graph.MAX_NODES)
            for pc, seq in blocks.items():
                target, = seq[-1][2]
                if pc not in members and target in members:
                    self.assertIn(target, ingress)
        # Missing targets and indirect jumps create no speculative edges.
        blocks, spans = inventory([(0, 'eb06 ffe0')])
        self.assertEqual(native_graph.select_static(blocks, spans, {}, BASE), [])
        # The lowest PC in the second component is an indirect exit.
        blocks, spans = inventory([(0, 'ffe0'), (8, '75f6 ebfc'), (32, 'ebfe')])
        _, loop = native_graph.select_static(blocks, spans, {}, BASE+32)
        self.assertEqual(loop.roots, (1,))
        self.assertEqual([n.successors for n in loop.nodes], [(), (0, 2), (1,)])

    def test_inventory_markers(self):
        blocks, spans = inventory([(0, '488b4608 488b348e 488b36 488b0d00000000 ff36 488d06')])
        def render(data):
            return '\n'.join(arm.emit(blocks, spans, set(), offsets={}, data_offsets=data))
        self.assertNotIn('m.inventory(', render(False))
        text = render(True)
        markers = [line for line in text.splitlines() if 'm.inventory(' in line]
        self.assertEqual([line.split('Kind::')[1].split(',')[0] for line in markers],
                         ['first', 'indexed', 'replacing', 'fixed', 'first'])
        self.assertTrue(markers[-1].endswith(', true);'))
        self.assertEqual(text.count('#ifdef PS5_ARM_MEMORY_STATS'), len(markers))

    def test_ordinary_data_proofs(self):
        def emitted(raw):
            blocks, spans = inventory([(0, raw)])
            return '\n'.join(arm.emit(blocks, spans, set(), offsets={}, data_offsets=True))

        # Two writable groups meet in reverse address order.
        body = emitted('894704 8b4f04 4889fa 8907 8b1f')
        self.assertEqual(body.count('m.affine_ram<'), 1)
        self.assertIn('m.affine_ram<1>(regs[7], 0LL, 8)', body)
        self.assertEqual(body.count('window0, 4, 4, 1)'), 2)
        self.assertEqual(body.count('window0, 0, 4, 1)'), 2)
        self.assertNotIn('if (!window0', body)
        self.assertIn('m.affine_ram<0>(regs[7], -4LL, 8)', emitted('8b47fc 4889fa 8b0f'))
        # Two touching groups would exceed the 256-byte bound together.
        wide = emitted('8b07 8b8ffc000000 4889fa 8b8f00010000')
        self.assertIn('m.affine_ram<0>(regs[7], 0LL, 256)', wide)
        self.assertEqual(wide.count('m.affine_operand<'), 2)

        # A read-only prefix remains eligible on a protected page.
        mixed = emitted('8b07 8b4f04 4889fa 894f08 8b5f08')
        self.assertIn('m.affine_ram<0>(regs[7], 0LL, 8)', mixed)
        self.assertIn('m.affine_ram<1>(regs[7], 8LL, 4)', mixed)

        # Partial, helper, implicit and pointer-replacing writes all kill
        # the prior definition. Indexed operands and gaps stay independent.
        for raw in ('8b07 40b780 8b0f', '8b07 c5fa2cf9 8b0f', '8b38 41f7f1 8b08',
                    '488b3f 488b3f', '8b07 4889fa 8b0c57', '8b07 4889fa 8b4f05'):
            with self.subTest(raw=raw):
                self.assertNotIn('m.affine_ram<', emitted(raw))

    def test_data_offsets(self):
        # A copy reads RSI without changing it. The final load can
        # overwrite RSI after using its old value to address the operand.
        blocks, spans = inventory([(0, '488b4608 4889f2 488b7610 eb00 ebf1')])
        graph, = choose(blocks, spans, [0, 13, 0, None]*3)
        self.assertFalse(arm.fuse(blocks[BASE]))  # No retry capability.

        def render(**options):
            return '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], **options))

        with self.assertRaisesRegex(ValueError, 'data offsets require graph offsets'):
            render(data_offsets=True)
        baseline = render(offsets={})
        self.assertEqual(baseline, render(offsets={}, data_offsets=False))
        self.assertNotIn('m.affine_ram', baseline)
        self.assertNotIn('PS5_ARM_DATA_OFFSETS', baseline)
        text = render(offsets={}, data_offsets=True, edge_accounting=True, flag_flow=True)
        self.assertIn('#define PS5_ARM_DATA_OFFSETS 1', text)
        self.assertIn(f'return graph{BASE}(m);', text)
        fast, retry = text.split('L0: {')[1].split('L1: {')[0].split('R0:')
        self.assertIn('if (m.data_offsets)', fast)
        self.assertNotIn('data_ranges', text)
        self.assertNotIn('m.data_address(', text)
        self.assertNotIn('DataRanges<', text)
        self.assertEqual(fast.count('m.proven_ram<'), 1)
        self.assertIn('m.proven_ram<0>(regs[6], 8LL, 16)', fast)
        self.assertIn('if (!data6) goto R0;', fast)
        self.assertEqual(fast.count('m.read<8>(m.operand<false, true>'), 2)
        self.assertIn('data6, 0, 8, 0)', fast)
        self.assertIn('data6, 8, 8, 0)', fast)
        self.assertEqual(retry.count('m.read<8>('), 2)
        self.assertNotIn('m.operand<', retry)
        combined = render(offsets={}, state_transfer=True, data_offsets=True, frame_offsets=True)
        self.assertIn('m.proven_ram<0>(regs[6], 8LL, 16)', combined)
        self.assertIn('regs[6] = m.r[6];', combined)
        self.assertNotIn('std::memcpy(regs,', combined)
        blocks[BASE][1][1].append('m.r[6] = 0;')
        with self.assertRaisesRegex(ValueError, 'noncanonical graph data helper'):
            render(offsets={}, data_offsets=True)

    def test_data_base_lifetime(self):
        def plan(raw):
            blocks, _ = inventory([(0, raw)])
            seq = blocks[BASE]
            self.assertEqual(len(seq), 3)
            return graph_offsets.data_spans(seq, arm.fuse)

        # The span includes the entire final operand and needs write access.
        probes, slots = plan('488946f9 4889f2 8b5e0c')
        self.assertEqual(probes, [('data6', 'm.proven_ram<1>(regs[6], -7LL, 23)')])
        self.assertIn('data6, 19, 4, 1)', slots[2])
        for raw in ('488b4608 4088d6 488b7610',      # partial SIL write
                    '488b4608 c5fa2cf1 488b7610',    # helper writes ESI
                    '488b38 41f7f1 488b7008',        # DIV implicitly writes RAX
                    '488b4608 4889f2 488b441610',    # dynamic index
                    '488b4608 4889f2 488b8690040000'):  # over 1 KiB
            with self.subTest(raw=raw):
                self.assertEqual(plan(raw), ([], {}))

    def test_object_edges(self):
        def plan(nodes):
            vertices, blocks = [], {}
            for k, (code, edges) in enumerate(nodes):
                pc = BASE + k*256
                raw = bytes.fromhex(code)
                seq = [(i, *arm.lower(i)) for i in arm.decoder.disasm(raw, pc)]
                blocks[pc] = seq
                vertices.append(native_graph.Block(pc, len(seq), len(raw), '', edges))
            graph = native_graph.Graph((0, len(nodes)-1), tuple(vertices))
            stats = graph_offsets.object_inventory([graph], blocks, arm.fuse)
            stack = graph_offsets.plan(graph, blocks, arm.fuse)
            return stats, *graph_offsets.object_spans(graph, blocks, arm.fuse, {}, stack)

        load, store = '488b4608', '48895e10'
        # One incoming arm overwrites SIL. Its target is also an external
        # root. Only the proven edge may jump to the specialized label.
        stats, probes, carry, slots = plan([(load, (1, 2)), (store, (3,)),
                                           (load + '4088d6', (3,)), (load, (0,))])
        self.assertEqual(stats, dict(definitions=4, incoming=4, reusable=4))
        self.assertEqual(carry, {(0, 1), (0, 2), (1, 3), (3, 0)})
        self.assertEqual(set(probes.values()), {'m.proven_ram<1>(regs[6], 8LL, 16)'})
        self.assertIn('object, 8, 8, 1)', slots[1][0])
        for first in (load + '4088d6', load + 'c5fa2cf1', '488b7608'):
            stats, probes, carry, slots = plan([(first, (1,)), (store, ())])
            self.assertEqual(stats['reusable'], 0)
            self.assertFalse(probes or carry or slots)
        self.assertFalse(plan([('488b38 41f7f1', (1,)), ('488b7008', ())])[2])
        self.assertFalse(plan([(load, (1,)), ('488b8690040000', ())])[2])
        # Count potential reuse through transparent nodes independently
        # from the more conservative adjacent-node specialization.
        stats, _, carry, _ = plan([(load, (1,)), ('4889fa', (2,)), (store, ())])
        self.assertEqual(stats['reusable'], 1)
        self.assertFalse(carry)

    def test_data_suffix_retry(self):
        # XMM8 is pending when a partial write establishes the new base.
        # Both stores must publish it on failure, including the retry.
        blocks, spans = inventory([(0, 'c57b1007 4088d6 48894608 48895e10 eb0f'),
                                   (32, 'c5791307 c3')])
        graph, = choose(blocks, spans, [0, 32, None]*3)
        graph = replace(graph, roots=(0,))
        self.assertEqual(len(arm.fuse(blocks[BASE])), 1)  # Already fused.
        text = '\n'.join(arm.emit(blocks, spans, set(), graphs=[graph], offsets={},
                                  data_offsets=True, flag_flow=True))
        body = text.split('L0: {')[1].split('L1: {')[0]
        self.assertEqual(body.count('m.record_entry('), 1)
        self.assertEqual(body.count('loaded |= 1u << 8;'), 1)
        self.assertEqual(body.count('regs[6] ='), 1)
        self.assertLess(body.index('regs[6] ='), body.index('m.proven_ram<1>'))
        fast, retry = body.split('R0:')
        self.assertIn('m.data_offsets ? nullptr : m.affine_ram<1>', retry)
        for variant in (fast, retry):
            sites = [line for line in variant.splitlines() if 'm.write<' in line]
            self.assertEqual(len(sites), 2)
            self.assertTrue(all('m.publish_scalar(8, scalar);' in line for line in sites))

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

    def test_ordinary_fixed_reads(self):
        # Include a negative displacement, a store and a crossing qword.
        rows = [(0, '488b05f9efffff'), (16, '488905e9efffff'), (32, '488b05d5ffffff')]
        blocks, spans = inventory(rows)
        text = '\n'.join(arm.emit(blocks, spans, set(blocks), arm_runtime=True,
                                  image=(BASE, bytes(4096)), offsets={(BASE, BASE+16): 9}))
        self.assertEqual(text.count('m.fixed_read<'), 1)
        self.assertIn('m.fixed_read<0xff000ULL, true>()', text)
        self.assertIn('fixed_read_pages{0xff000ULL}', text)
        self.assertIsNone(native_graph_emit.fixed_read(blocks[BASE+32][0][0]))
        full = list(range(0, 8*4096, 4096))
        self.assertEqual(native_graph_emit.ordinary_pages(full, [], blocks, {(BASE, BASE+16): 9}), full)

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

    def test_static_policy_cli(self):
        with TemporaryDirectory() as directory:
            raw = Path(directory) / 'loop'
            raw.write_bytes(bytes.fromhex('eb00ebfc'))
            for policy in ('pruned', 'structural'):
                header = raw.with_suffix('.' + policy)
                cmd = [sys.executable, '-B', arm.__file__, '--base', hex(BASE),
                       '--static-graph-policy', policy, '--output', header]
                rejected = subprocess.run(cmd + ['--raw', raw], text=True, capture_output=True)
                self.assertIn('--static-graph-policy requires --static', rejected.stderr)
                self.assertFalse(header.exists())
                subprocess.run(cmd + ['--static', raw, '--entry', hex(BASE)],
                               check=True, capture_output=True)
                self.assertIn(f'return graph{BASE}(m);', header.read_text())
                self.assertNotIn('m.transfer(', header.read_text())

    def test_compiled_services(self):
        # A pending XMM0 crosses two jumps and a direct CALL. The PLT
        # loads its slot with a negative displacement and validates it.
        blocks, spans = inventory([(0, 'c5fa1006 c5fa1107 eb00 eb00 e803000000 ffc0 c3 ff25 e6feffff')])
        path = [0, 10, 12, 20]
        graph, = choose(blocks, spans, (path + [None])*3)
        call = 'm.try_service(0x100014ULL, 0xfff00ULL);'
        args = blocks, spans, set()
        opts = dict(graphs=[replace(graph, roots=(0,))], offsets={}, flag_flow=True, edge_accounting=True)
        self.assertNotIn('m.try_service', '\n'.join(arm.emit(*args, **opts)))
        text = '\n'.join(arm.emit(*args, **opts, compiled_services=True))
        self.assertEqual(text.count(call), 2)  # Graph and ordinary fallback.
        self.assertIn('return save(0x100014ULL, credit - 5, visits + 4, true);', text)
        self.assertIn('m.publish_scalar(0, scalar); { save(target, credit - 6, visits + 4); ' + call, text)
        self.assertIn('m.commit(target, budget - 1);\n    ' + call + '\n    return;', text)
        regions = {BASE: [BASE+p for p in path]}
        text = '\n'.join(arm.emit(*args, regions=regions, compiled_services=True))
        self.assertIn('publish(target, 6, 4, 16, 0); ' + call + ' return;', text)

    def test_compiled_services_exclusions(self):
        # Indirect CALL, register and indexed JMP, noncanonical slot, RET.
        for raw in ('ff1500000000', 'ffe0', 'ff24c5a0000000', 'ff2500000080', 'c3'):
            blocks, spans = inventory([(0, raw)])
            args = blocks, spans, set()
            self.assertEqual(list(arm.emit(*args)), list(arm.emit(*args, compiled_services=True)))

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
        self.assertFalse(graph_scalar.plan(graph, blocks, {}).regs)
        self.assertEqual(graph_scalar.plan(graph, blocks, {}, transfer=True).regs, (8,))
        copy, store, legacy = blocks[BASE+6]
        lanes = graph_scalar.lanes
        self.assertEqual(graph_state.effects(*copy), (lanes(1, 4), lanes(0)))
        self.assertEqual(graph_state.effects(*store)[0], lanes(8, 1) | (1 << 7))
        self.assertEqual(graph_state.effects(*legacy)[1], lanes(1, 1))
        self.assertEqual(graph_state.effects(*blocks[BASE][0])[1], lanes(8))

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
        self.assertEqual(join.count('m.read<'), 3)  # Load, CMP, RET.
        for line in join.splitlines():
            if 'if (left' in line or 'm.cancel' in line or 'uint64_t value; if (!m.read<' in line:
                self.assertIn('if (flag_tag == 1) integer::add', line)
                self.assertIn('if (flag_tag == 2) integer::logic', line)
                self.assertNotIn('[[clang::always_inline]]', line)
        self.assertNotIn('flag_tag', next(line for line in join.splitlines() if 'm.write<' in line))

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
                if any(key in line for key in ('if (left', 'm.cancel', 'm.read<', 'm.write<')):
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
            self.assertEqual(graph_scalar.plan(graph, blocks, hits).regs, (expected,))

    def test_scalar_pair(self):
        # Each stream has a superseding load. A tie selects the two lowest
        # indices. A copy observing only XMM0 leaves XMM8 pending.
        loads = 'c5fa1006 c57a1006 c57a100e '
        blocks, spans = inventory([(0, loads*2 + 'c5f810e0 eb00 c5791307 ffe0')])
        graph, = choose(blocks, spans, [0, 30, None]*3)
        graph = replace(graph, roots=(0,))
        plan = graph_scalar.plan(graph, blocks, {}, transfer=True)
        self.assertEqual(plan, graph_scalar.Plan((8, 0), (0, 1 << 8)))
        self.assertEqual(graph_scalar.plan(graph, blocks, {}), graph_scalar.Plan((0, 8), (0, 0)))
        lines = list(native_graph_emit.emit(graph, blocks, arm.bind, arm.lower, arm.fuse,
                                            offsets={}, state_transfer=True))
        copy = next(j for j, line in enumerate(lines) if 'fp::copy' in line)
        self.assertEqual(lines[copy-1].strip(), 'm.publish_scalar(0, scalar1);')
        self.assertTrue(any('m.write<8>' in line and ', scalar)' in line for line in lines[copy:]))

    def test_scalar_partial_join(self):
        # Only the first root supplies XMM9. Its repeated load qualifies
        # locally, but only XMM8 can cross both edges into the store.
        blocks, spans = inventory([(0, 'c57a1006 c57a100b c57b100b eb06 c57b1006 eb00 c5791307 c57b114f08 ffe0')])
        graph, = choose(blocks, spans, [0, 20, None, 14, 20, None]*3)
        graph = replace(graph, roots=(0, 1))
        self.assertEqual(graph_scalar.plan(graph, blocks, {}), graph_scalar.Plan((8, 9), (0, 0, 256)))
        text = '\n'.join(native_graph_emit.emit(graph, blocks, arm.bind, arm.lower, arm.fuse, offsets={}))
        self.assertIn('m.publish_scalar(9, scalar1); goto L2;', text)
        self.assertIn('m.store_vec<8>', text.split('L2:')[1])

    def test_scalar_cyclic_join(self):
        # Two external roots load XMM8 at different widths. Both reach
        # the same store, which branches back to the roots via a loop.
        blocks, spans = inventory([(0, 'c57a1006 eb06 c57b1003 eb00 c5791307 75f4 ebec')])
        graph, = choose(blocks, spans, [0, 12, 6, 12, 18, 0, None]*3)
        graph = replace(graph, roots=(0, 1))
        self.assertEqual(graph_scalar.plan(graph, blocks, {}),
                         graph_scalar.Plan((8,), (0, 0, 256, 256)))
        # An external entry at the store, or a different lowering on
        # just one predecessor, prevents forwarding at the join.
        direct = replace(graph, roots=(0, 1, 2))
        self.assertFalse(graph_scalar.plan(direct, blocks, {}).regs)
        i, _, out, cc = blocks[BASE+6][0]
        blocks[BASE+6][0] = (i, ['other_vector_helper();'], out, cc)
        self.assertFalse(graph_scalar.plan(graph, blocks, {}).regs)

    def test_scalar_barrier(self):
        # An independent XMM0 load preserves XMM8. A vector helper in
        # the same position must force publication before the last store.
        for middle, expected in [('c5fa1006', (8,)), ('c5ba58d3', ())]:
            blocks, spans = inventory([(0, f'c57a1006 {middle} c5791307 eb00 ffe0')])
            graph, = choose(blocks, spans, [0, 14, None]*3)
            self.assertEqual(graph_scalar.plan(graph, blocks, {}).regs, expected)

    def test_legacy_xmm_barrier(self):
        # A pending VMOVSS must reach XMM8 before destructive PXOR. A store
        # after PXOR cannot forward the value loaded before it.
        for transfer in (False, True):
            blocks, spans = inventory([(0, 'c57a1006 66450fefc0 c5791307 eb00 ffe0')])
            graph, = choose(blocks, spans, [0, 15, None]*3)
            self.assertFalse(graph_scalar.plan(graph, blocks, {}, transfer=transfer).regs)
            read, _ = graph_state.effects(*blocks[BASE][1])
            self.assertTrue(read & graph_scalar.lanes(8))

            # An earlier store selects XMM8 for forwarding. Check the
            # generated publication order even when that optimization runs.
            blocks, spans = inventory([(0, 'c57a1006 c5791307 66450fefc0 c5791307 eb00 ffe0')])
            graph, = choose(blocks, spans, [0, 19, None]*3)
            lines = list(native_graph_emit.emit(graph, blocks, arm.bind, arm.lower, arm.fuse,
                                                offsets={}, state_transfer=transfer))
            start = next(j for j, line in enumerate(lines) if 'fp::LegacyXmm' in line)
            self.assertEqual(lines[start-1].strip(), 'm.publish_scalar(8, scalar);')

    def test_fx_state_barrier(self):
        # Forward the first store, then flush before reading or replacing
        # the XMM bank. The second store must use the live register.
        for op in ('0fae07', '0fae0f'):
            blocks, spans = inventory([(0, f'c57a1006 c5791307 {op} c5791307 eb00 ffe0')])
            graph, = choose(blocks, spans, [0, 17, None]*3)
            for transfer in (False, True):
                lines = list(native_graph_emit.emit(graph, blocks, arm.bind, arm.lower, arm.fuse,
                                                    offsets={}, state_transfer=transfer))
                start = next(j for j, line in enumerate(lines) if 'x87::native<' in line)
                self.assertEqual(lines[start-1].strip(), 'm.publish_scalar(8, scalar);')
                self.assertTrue(any('m.store_vec<' in line for line in lines[start+1:]))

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
