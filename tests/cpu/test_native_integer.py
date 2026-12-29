"""Generate and execute synthetic native integer code with the checked Machine."""
from dataclasses import replace
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools'))
import arm_native
import fex_regions_aot as aot
import graph_flag_flow
import graph_flags
import graph_state
import native_graph
import native_integer


def decode(hex_bytes):
    raw = bytes.fromhex(hex_bytes)
    insn = next(aot.decoder.disasm(raw, 0x100000))
    assert insn.size == len(raw)
    return insn


def flag_graph(code, path, roots=(0,)):
    base = 0x100000
    blocks, spans, _ = arm_native.inventory([dict(pc=base, hex=code, retired=1)], 1)
    trace = [base + offset if offset is not None else 0 for offset in path] * 2
    graph, = native_graph.select(blocks, spans, trace, arm_native.continuations(blocks))
    return replace(graph, roots=roots), blocks


class NativeInteger(unittest.TestCase):
    def test_dynamic_access_grants(self):
        # Neither masked lanes nor signed bit indices can use the nominal
        # memory width for a fixed grant. Cache helpers own their probes.
        pc = 0x100000
        for code in ('c4e2752c0f c4e2752e17',       # VMASKMOVPS [rdi]
                     'c4e2752d0f c4e2752f17',       # VMASKMOVPD [rdi]
                     'f00fb31424 f00fab1424',       # LOCK BTR/BTS [rsp], edx
                     '660fae3424 0fae3c24',         # CLWB/CLFLUSH [rsp]
                     'c4e2f58c4d00 c4e2f58e5500',   # VPMASKMOVQ [rbp]
                     'c4e2758c0c24 c4e2758e1424'):  # VPMASKMOVD [rsp]
            blocks, _, _ = arm_native.inventory([dict(pc=pc, hex=code, retired=1)], 1)
            seq = blocks[pc]
            self.assertEqual(len(seq), 2)
            self.assertFalse(arm_native.fuse(seq, stack_singles=True, data_singles=True))
            self.assertEqual(arm_native.native_region.grants([pc], blocks), ([], {}))
            for i, *_ in seq:
                with self.assertRaises(aot.Unsupported):
                    arm_native.lower(i, 'proof')

    def test_locked_cmpxchg_fusion(self):
        # A mismatch replaces RAX. The next access cannot reuse the old grant.
        for code in ('f0480fb108', 'f00fb108', '8700', 'f0480fc708', '8620', 'f00fc020'):
            blocks, _, _ = arm_native.inventory([dict(pc=0x100000, hex=code+'488b10', retired=1)], 1)
            self.assertEqual(len(blocks[0x100000]), 2)
            self.assertFalse(arm_native.fuse(blocks[0x100000]))
        # The second mismatch output of CMPXCHG16B invalidates RDX too.
        code = 'f0480fc70a 488b02'
        blocks, _, _ = arm_native.inventory([dict(pc=0x100000, hex=code, retired=1)], 1)
        self.assertEqual(len(blocks[0x100000]), 2)
        self.assertFalse(arm_native.fuse(blocks[0x100000]))
        for code in ('480fb10f', '64f0480fb10f', '67f0480fb10f',
                     '67870f', '87c8', '64f348a5', '67f348a5', 'f3a5'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                arm_native.lower(decode(code))

    def test_hints_and_locked_carry(self):
        pc = 0x100000
        rows = [dict(pc=pc, hex='0f184d00 0f0d4d00', retired=1)]
        blocks, _, _ = arm_native.inventory(rows, 1)
        self.assertEqual(len(blocks[pc]), 2)
        self.assertFalse(arm_native.fuse(blocks[pc], stack_singles=True, data_singles=True))
        self.assertEqual(arm_native.native_region.grants([pc], blocks), ([], {}))
        for code in ('f0fe07', 'f0fe0f', 'f0ff07', 'f048ff0f'):
            i = decode(code)
            self.assertEqual(graph_state.effects(i, *arm_native.lower(i)),
                             (1 << 7 | graph_state.FLAGS, graph_state.FLAGS))

    def test_indexed_prefetchnta(self):
        # PREFETCHNTA [rdi + r8*2 + 1] followed by a carry-dependent backedge.
        pc, hint = 0x100000, '420f18444701'
        rows = [dict(pc=pc, hex=hint + '72f8', sources=['entry'])]
        blocks, spans, observed = arm_native.inventory(rows, 1)
        seq = blocks[pc]
        self.assertEqual(seq[0][1:], ([], [pc + 6], None))
        self.assertEqual(graph_state.effects(*seq[0]), (0, 0))
        self.assertFalse(arm_native.fuse(seq, stack_singles=True, data_singles=True))
        graph, = native_graph.select_static(blocks, spans, {}, pc)
        text = '\n'.join(arm_native.emit(blocks, spans, observed, graphs=[graph], offsets={},
                                         data_offsets=True, edge_accounting=True, flag_flow=True))
        self.assertIn('if (credit < 2)', text)  # The hint still costs one instruction.
        self.assertNotIn('ram<', text)
        self.assertNotIn('m.inventory(', text)
        for prefix in ('64', '66', '67'):
            with self.subTest(prefix=prefix), self.assertRaises(aot.Unsupported):
                arm_native.lower(decode(prefix + hint))

    def test_rep_restart(self):
        pc = 0x100000
        rows = [dict(pc=pc, hex='90f348a590', retired=1)]
        blocks, spans, _ = arm_native.inventory(rows, 1)
        self.assertEqual(list(blocks), [pc, pc + 1, pc + 4])
        seq = blocks[pc + 1]
        self.assertEqual(graph_state.block_effects(seq), (0xc2 | graph_state.FLAGS, 0xc2))
        native_graph.select_static(blocks, spans, {}, pc)

    def test_legacy_byte_effects(self):
        flags = graph_state.FLAGS
        for code, uses, writes in (
                ('84e0', 1, flags),       # TEST AL,AH
                ('08ef', 10, 8 | flags), # OR BH,CH
                ('0aef', 10, 2 | flags), # OR CH,BH
                ('f6d4', 1, 1),          # NOT AH
                ('f617', 128, 0),        # NOT byte [RDI]
                ('88e0', 1, 1),          # MOV AL,AH
                ('883f', 136, 0),        # MOV [RDI],BH
                ('3837', 132, flags),    # CMP [RDI],DH
                ('40f6d4', 16, 16)):     # NOT SPL
            with self.subTest(code=code):
                i = decode(code)
                body, _, _ = arm_native.lower(i)
                self.assertEqual(graph_state.gpr_effects(i, body), (uses, writes))
        for code in ('8427', '0827', '0a27', '6684e0', '6708e0', '64f6d4'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                arm_native.lower(decode(code))

    def test_inherited_carry(self):
        # ADD, then a faultable store followed by two readers. Neither
        # branch overwrites the flags, even on a side exit.
        graph, blocks = flag_graph('89f8 83c001 eb00 4889c2 488916 7202 7302', [0, 7, 15])
        self.assertFalse(graph_flag_flow.Flow(graph, blocks).writers)
        flow = graph_flag_flow.Flow(graph, blocks, transfer=True)
        recipe = flow.writers[0, 1]
        self.assertEqual(flow.edge(0, 1, 'go'), 'go')
        self.assertEqual(flow.condition(1).condition(2), 'uint32_t(flag_a + flag_b) < flag_a')
        self.assertEqual(flow.condition(2).condition(3), '!(uint32_t(flag_a + flag_b) < flag_a)')
        self.assertIn(recipe.recover(), flow.recover(flow.states[1][1], 'fault'))
        self.assertIn(recipe.recover(), flow.edge(1, None, 'exit'))
        i, body, _, cc = blocks[graph.nodes[1].pc][1]
        with self.assertRaisesRegex(ValueError, 'changed graph flag flow'):
            flow.check(1, 1, i, body + ['m.flags |= 1;'], cc)

    def test_inherited_join(self):
        # Two external producers. Only matching operation and width allow
        # direct consumption. A third external entry always supplies flags.
        for op in ('01d1', '29d1', '00d1', 'ffc1', '11d1', 'd3e1', '8bd1'):
            with self.subTest(op=op):
                graph, blocks = flag_graph(f'01d0 eb04 {op} eb00 7202',
                                           [0, 8, None, 4, 8, None], (0, 1))
                flow = graph_flag_flow.Flow(graph, blocks, transfer=True)
                self.assertEqual(flow.condition(2) is not None, op == '01d1')
                external = replace(graph, roots=(0, 1, 2))
                self.assertFalse(graph_flag_flow.Flow(external, blocks, transfer=True).writers)

    def test_inherited_call(self):
        for ret in ('c3', 'f3c3'):
            with self.subTest(ret=ret):
                graph, blocks = flag_graph(f'01d0 e802000000 7202 {ret}', [0, 9, 7])
                flow = graph_flag_flow.Flow(graph, blocks, transfer=True)
                recipe = flow.condition(1)
                self.assertEqual(recipe, flow.writers[0, 0])
                self.assertIn(recipe.recover(), flow.recover(flow.states[0][1], 'call_fault'))
                self.assertIn(recipe.recover(), flow.recover(flow.states[2][0], 'ret_fault'))

    def test_xor_high_source_graph(self):
        # A partial write needs the old destination even when the source aliases it.
        for code, dst, src in (('30e1', 1, 0), ('30e0', 0, 0), ('4030e1', 1, 4),
                               ('4030e0', 0, 4), ('4430e1', 1, 12)):
            with self.subTest(code=code):
                insn = decode(code)
                body, edges, cc = arm_native.lower(insn)
                self.assertEqual(edges, [insn.address + insn.size])
                self.assertIsNone(cc)
                self.assertEqual(graph_state.gpr_effects(insn, body),
                                 ((1 << src) | (1 << dst), graph_state.FLAGS | (1 << dst)))
                self.assertEqual(graph_flags.producer(insn, body), graph_flags.Recipe('logic', 8))

    def test_xor_high_source_refusals(self):
        # High destination, reverse opcode, memory destination and legacy override.
        for code in ('30c4', '30e4', '32cc', '3027', '6630e1'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                arm_native.lower(decode(code))

    def test_keep_original_lowering(self):
        for code in ('89d1', '48c7c0feffffff', 'e809000000', '7402', 'c3'):
            insn = decode(code)
            self.assertEqual(native_integer.lower(insn), aot.lower(insn))

    def test_refuse_unsupported(self):
        # Locked memory RMW, segment base, high byte, segmented indirect, vector.
        for code in ('67f0fe07', '64f0fe0f', '640fb707', '0f94c4',
                     '64ff10', '0f28c1', '670fb707'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                native_integer.lower(decode(code))

    def test_refuse_bit_operations(self):
        # Narrow MULX, bit strings, segment/addr-size override.
        for code in ('c4e27bf6c1', '0fa307', '0fbb07',
                     'c4e37bf00504000000ff', '660fba2701', '64c4e269f707', '67c4e269f707'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                native_integer.lower(decode(code))

    def test_refuse_unsupported_btr(self):
        # Bit strings and narrow immediate BTR.
        for code in ('480fb317', '660fbaf001'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                arm_native.lower(decode(code))

    def test_comparison_graph_effects(self):
        # Explicit strings read EAX/EDX. Both index forms replace RCX,
        # while a mask result writes XMM0 and no general register.
        flags = graph_state.FLAGS
        for code, reads, writes in (
                ('c5f564c2', 0, 0), ('c5fdd7c1', 0, 1),
                ('c5f17507', 1 << 7, 0), ('c4e2713e07', 1 << 7, 0),
                ('c5f82fc2', 0, flags), ('c4e2790e0f', 1 << 7, flags),
                ('c4e2790fca', 0, flags), ('c4e27d170f', 1 << 7, flags),
                ('c4e37961ca00', 5, flags | 2), ('c4e37963ca0c', 0, flags | 2),
                ('c4e37962ca40', 0, flags)):
            with self.subTest(code=code):
                insn = decode(code)
                body, edges, cc = arm_native.lower(insn)
                self.assertEqual(edges, [insn.address + insn.size])
                self.assertIsNone(cc)
                self.assertEqual(graph_state.gpr_effects(insn, body), (reads, writes))

    def test_refuse_unsupported_packed_variants(self):
        # Keep other operand widths, memory directions and register forms checked.
        for code in ('c5f17c0f', '67c5fd6f07', '64c5f97f07', 'c4a17d6fc2',
                     '67c4e27d5907'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                arm_native.lower(decode(code))

    def test_refuse_unsupported_integer_variants(self):
        for code in ('480fab17', '660fbae801', '66f30fbc07', '480fbcc1',
                     '67c4e268f5c1', '66c10703', '660fc8'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                native_integer.lower(decode(code))

    def test_scalar_guard_invalidation(self):
        # POP RSP loads an arbitrary new stack. Writes to AH change the
        # address in RAX even though Capstone reports the byte register.
        pc = 0x100000
        for code in ('488b0424 5c 488b0c24', '488b08 10c4 488b10', '488b08 c0cc01 488b10',
                     '488b08 42f6644701 488b10', '488b08 660f38f6c1 488b10',
                     '64488b042520000000 64c704252000000078563412'):
            with self.subTest(code=code):
                blocks, _, _ = arm_native.inventory([dict(pc=pc, hex=code, retired=1)], 1)
                self.assertEqual(len(blocks[pc]), len(code.split()))
                self.assertFalse(arm_native.fuse(blocks[pc]))
                self.assertEqual(arm_native.native_region.grants([pc], blocks), ([], {}))

    def test_scalar_carry_and_conditional_flag_effects(self):
        flags = graph_state.FLAGS
        for code in ('f5', '4811c8', '48831fff', '48d327', '48d3c1', '0facd001',
                     '6683d080', '660f38f6c1', '66450f38f6d2', 'c02f20', '41c0ca01'):
            with self.subTest(code=code):
                i = decode(code)
                body, edges, cc = arm_native.lower(i)
                uses, writes = graph_state.effects(i, body, edges, cc)
                self.assertTrue(uses & flags and writes & flags)
                self.assertIsNone(graph_flags.producer(i, body))

    def test_byte_shift_grant(self):
        # The masked count is zero. The guest still needs write permission.
        pc = 0x100000
        blocks, _, _ = arm_native.inventory([dict(pc=pc, hex='8a07 c02f20', retired=1)], 1)
        group, = arm_native.fuse(blocks[pc])
        self.assertTrue(group['write'])
        self.assertEqual((group['start'], group['end']), (0, 1))

    def test_indirect_targets(self):
        for code in ('ffd0', 'ff10', 'ff20', 'ff25f0ffffff'):
            with self.subTest(code=code):
                insn = decode(code)
                body, edges, cc = native_integer.lower(insn)
                self.assertEqual(edges, [])
                self.assertIsNone(cc)
                self.assertTrue(any('memory.text(target)' in line for line in body))
                with self.assertRaises(aot.Unsupported):
                    aot.lower(insn)

    def test_generated_instructions(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            bodies = ['''
struct AtomicMachine : Machine {
    template<bool Write> uint8_t* ram(uint64_t address, unsigned width) {
        static_assert(Write);
        return memory.lookup(address, width, 6);
    }
};
''']
            for code in ('486bc1ff', '0faf07', '668907', '668b07', '480fbf07',
                         '0fb707', '6683f8ff', 'ffc0', '48ffc8', '0f9507',
                         '0f4407', '48c1e002', 'd3e0', '99', 'f7f9', '48f7f9',
                         '48f7f1', '48f737', '4819c0', '81d8ffffffff', 'c4e2e8f5d1',
                         '83d8ff', '4183d880', '83d87f', '83d800',
                         '4983d0ff', '4881d000000080', '481500000000',
                         '19c0', '451bc1', '66f7f1', 'c4e268f5c1', 'c4e2e8f7c1',
                         'f00fb10f', '870f', 'f348a5'):
                insn = decode(code)
                lines, targets, cc = native_integer.lower(insn)
                self.assertEqual(targets, [] if code == 'f348a5' else [insn.address + insn.size])
                self.assertIsNone(cc)
                machine = 'AtomicMachine' if code in ('f00fb10f', '870f') else 'Machine'
                bodies.append(f'void op_{code}({machine}& m) {{\n' + '\n'.join(lines) +
                              f'\nm.retire({targets[0] if targets else "target"});\n}}')
            # A synthetic table keeps the production header self-contained.
            (folder / 'fixture.hpp').write_text('\n'.join(bodies) + '''
static constexpr Region regions[] = {{{}, op_486bc1ff}};
static constexpr Entry entries[] = {{0x100000, 0}};
''')
            (folder / 'test.cpp').write_text(CPP)
            binary = folder / 'integer'
            env = os.environ.copy()
            if sys.platform == 'darwin' and not env.get('SDKROOT'):
                env['SDKROOT'] = subprocess.check_output(
                    ['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
            subprocess.run([env.get('CXX', 'c++'), '-std=c++20', '-O2',
                            '-I', REPO / 'include', '-I', REPO / 'src/cpu', '-I', folder,
                            '-DPS5_FEX_STATIC_HEADER="fixture.hpp"', folder / 'test.cpp',
                            REPO / 'src/cpu/fex_memory.cpp', '-o', binary], check=True, env=env)
            subprocess.run([binary], check=True)


CPP = r'''
#include "fex_static_regions.hpp"
#include <cassert>
using namespace ps5::cpu;
using namespace ps5::cpu::aot;
int main() {
    FexMemory memory;
    auto* bytes = memory.map(0x2000, 4096, 6);
    uint64_t r[16]{};
    AtomicMachine m{{memory, r, 0x100000, 32, 0, 0, 0, nullptr, nullptr}};
    r[7] = 0x2001;
    r[1] = 1ULL << 63;
    op_486bc1ff(m);
    assert(r[0] == r[1] && m.flags == 0x885);
    bytes[1] = 3;
    r[0] = ~0ULL;
    op_0faf07(m);
    assert(r[0] == 0xfffffffd && m.flags == 0x80);

    r[0] = 0x723400008000ULL;
    op_668907(m);
    assert(bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0x80 && bytes[3] == 0);
    r[0] = ~0ULL;
    op_668b07(m);
    assert(r[0] == 0xffffffffffff8000ULL);
    op_480fbf07(m);
    assert(r[0] == 0xffffffffffff8000ULL);
    op_0fb707(m);
    assert(r[0] == 0x8000);
    op_6683f8ff(m);
    assert(m.flags == 0x91);
    r[0] = ~0ULL;
    op_ffc0(m);
    assert(r[0] == 0 && m.flags == 0x55);
    op_48ffc8(m);
    assert(r[0] == ~0ULL && m.flags == 0x95);
    op_0f9507(m);
    assert(bytes[1] == 1 && bytes[2] == 0x80);
    op_0f4407(m);
    assert(r[0] == 0xffffffff && m.flags == 0x95);
    m.flags = 0x40;
    op_0f4407(m);
    assert(r[0] == 0x8001 && m.flags == 0x40);
    r[0] = 1ULL << 62;
    op_48c1e002(m);
    assert(r[0] == 0 && m.flags == 0x845);
    r[0] = ~0ULL;
    r[1] = 32;
    op_d3e0(m);
    assert(r[0] == 0xffffffff && m.flags == 0x845);
    r[0] = -7ULL;
    r[1] = 3;
    op_99(m);
    assert(r[2] == 0xffffffff);
    op_f7f9(m);
    assert(r[0] == 0xfffffffe && r[2] == 0xffffffff && m.flags == 0x845);
    r[0] = -7ULL;
    r[2] = ~0ULL;
    op_48f7f9(m);
    assert(r[0] == -2ULL && r[2] == ~0ULL && m.flags == 0x845);
    assert(m.left == 15);

    // Invalid divisor, overflowing quotient, and a memory fault (even on
    // false CMOV) must leave the faulting instruction completely unretired.
    auto refuse = [&](auto operation) {
        const auto before = std::to_array(r);
        const auto pc = m.pc, left = m.left;
        const auto flags = m.flags;
        operation(m);
        assert(before == std::to_array(r) && pc == m.pc && m.left == left && m.flags == flags);
    };
    r[1] = 0;
    refuse(op_f7f9);
    r[1] = ~0ULL;
    r[0] = 1ULL << 63;
    refuse(op_48f7f9);
    r[0] = 0x80000000;
    refuse(op_f7f9);
    r[7] = 0x3000;
    refuse(op_0faf07);
    refuse(op_668907);
    refuse(op_0fb707);
    m.flags = 0x805;
    op_0f4407(m);
    assert(m.left == 15 && r[0] == 0x80000000 && m.flags == 0x805);

    // Unsigned division refuses zero, overflow, and faults before retirement.
    m.flags = 0x845;
    r[1] = r[2] = 0;
    refuse(op_48f7f1);
    refuse(op_66f7f1);
    r[1] = r[2] = 1;
    refuse(op_48f7f1);
    refuse(op_66f7f1);
    refuse(op_48f737);
    r[0] = 1;
    r[1] = 2;
    op_48f7f1(m);
    assert(r[0] == (1ULL << 63) && r[2] == 1 && m.flags == 0x845);
    op_4819c0(m);
    assert(r[0] == UINT64_MAX && m.flags == 0x95);
    op_81d8ffffffff(m);
    assert(r[0] == UINT32_MAX && m.flags == 0x95);
    op_83d8ff(m);
    assert(r[0] == UINT32_MAX && m.flags == 0x95);
    r[8] = 0xffffffff7fffffffULL;
    op_4183d880(m);
    assert(r[8] == 0x8000007e && m.flags == 0x885);
    r[0] = 0xffffffff80000000ULL;
    op_83d87f(m);
    assert(r[0] == 0x7fffff80 && m.flags == 0x810);
    r[0] = 1ULL << 32;
    op_83d800(m);
    assert(!r[0] && m.flags == 0x44);
    r[1] = UINT64_MAX;
    r[2] = 63;
    op_c4e2e8f5d1(m);
    assert(r[2] == INT64_MAX && m.flags == 0);
    r[2] = 64;
    op_c4e2e8f5d1(m);
    assert(r[2] == UINT64_MAX && m.flags == 0x81);
    r[2] = 256;
    op_c4e2e8f5d1(m);
    assert(r[2] == 0 && m.flags == 0x40);

    // Carry out when the immediate plus CF wraps, and signed overflow
    // in both directions. Preserve the non-arithmetic flags.
    m.left = 5;
    r[8] = 0;
    m.flags = 0x203;
    op_4983d0ff(m);
    assert(!r[8] && m.flags == 0x257);
    r[0] = 1ULL << 63;
    m.flags = 0x202;
    op_4881d000000080(m);
    assert(r[0] == 0x7fffffff80000000ULL && m.flags == 0xa07);
    r[0] = INT64_MAX;
    op_481500000000(m);
    assert(r[0] == (1ULL << 63) && m.flags == 0xa96);

    op_19c0(m);
    assert(!r[0] && m.flags == 0x246);
    r[8] = 0xffffffff80000000ULL;
    r[9] = 1ULL << 32;
    m.flags |= 1;
    op_451bc1(m);
    assert(r[8] == INT32_MAX && r[9] == (1ULL << 32) && m.flags == 0xa16 && !m.left);

    m.left = 32;
    r[0] = 0x11110001; r[2] = 0x22220001; r[1] = 2;
    op_66f7f1(m);
    assert(r[0] == 0x11118000 && r[2] == 0x22220001 && m.flags == 0xa16);
    r[1] = UINT64_MAX; r[2] = 31;
    op_c4e268f5c1(m);
    assert(r[0] == 0x7fffffff && m.flags == 0x202);
    r[2] = 32;
    op_c4e268f5c1(m);
    assert(r[0] == UINT32_MAX && m.flags == 0x283);
    r[2] = 0x4000;
    op_c4e2e8f7c1(m);
    assert(r[0] == UINT64_MAX && m.flags == 0x282);
    r[2] = 0;
    op_c4e2e8f7c1(m);
    assert(!r[0] && m.flags == 0x2c2);

    // Successful CMPXCHG does not write EAX. A mismatch zero extends it.
    auto word = [&](unsigned offset) {
        uint64_t value;
        std::memcpy(&value, bytes + offset, 8);
        return value;
    };
    r[7] = 0x2000; r[1] = 0xaaaaaaaa80000001; r[0] = 0x1234567800000007;
    std::memcpy(bytes, r, 8);
    op_f00fb10f(m);
    assert(r[0] == 0x1234567800000007 && word(0) == 0x1234567880000001 && m.flags == 0x246);
    op_f00fb10f(m);
    assert(r[0] == 0x80000001 && word(0) == 0x1234567880000001 && m.flags == 0xa87);
    r[1] = 0x100000003;
    const auto flags = m.flags;
    op_870f(m);
    assert(word(0) == 0x1234567800000003 && r[1] == 0x80000001 && m.flags == flags);
    for (auto addr : {0x2001, 0x3000}) {
        r[7] = addr;
        refuse(op_f00fb10f);
        refuse(op_870f);
        assert(word(0) == 0x1234567800000003);
    }
    r[7] = 0x2000;
    memory.protect(0x2000, 4096, 4);
    refuse(op_f00fb10f);
    refuse(op_870f);
    memory.protect(0x2000, 4096, 6);
    assert(word(0) == 0x1234567800000003);

    // One transfer per budget step. Overlap propagates the first value
    // instead of giving memmove semantics, in both directions.
    for (bool backwards : {false, true}) {
        m.flags = backwards ? 0x402 : 2;
        const auto start = backwards ? 16 : 0;
        const int step = backwards ? -8 : 8;
        std::memset(bytes, 0, 24);
        bytes[start] = 17;
        r[1] = 2; r[6] = 0x2000 + start; r[7] = r[6] + step;
        for (int j = 1; j <= 2; ++j) {
            op_f348a5(m);
            assert(m.pc == 0x100000 && r[1] == 2-j && word(start + j*step) == 17);
            assert(r[6] == 0x2000 + start + j*step && r[7] == r[6] + step);
        }
        r[6] = r[7] = UINT64_MAX;
        op_f348a5(m);
        assert(m.pc == 0x100003 && r[6] == UINT64_MAX && r[7] == UINT64_MAX);
    }
    m.flags = 0x845;
    r[1] = 2; r[6] = 0x2000; r[7] = 0x2ff8;
    const auto left = m.left;
    op_f348a5(m);
    assert(r[1] == 1 && r[6] == 0x2008 && r[7] == 0x3000 && m.pc == 0x100000);
    refuse(op_f348a5);
    auto* next = memory.map(0x3000, 4096, 6);
    bytes[8] = 29;
    op_f348a5(m);
    assert(!r[1] && next[0] == 29 && r[6] == 0x2010 && r[7] == 0x3008 && m.left == left-2);
}
'''

if __name__ == '__main__':
    unittest.main()
