"""Check shared continuation data against small, independently decoded images."""
from io import StringIO
from pathlib import Path
import struct
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import continuations, inventory, lower, verified_ret
from arm_prebuild import compact_heads
from arm_resume import Resumes, _index
from arm_static import discover


BASE = 0x101000000


def compiled(raw, *, pages=(), stats=False, compact=frozenset()):
    rows = discover(bytes.fromhex(raw), BASE, BASE)
    blocks, _, _ = inventory(rows, len(rows))
    shortcuts = continuations(blocks)
    predicted = {pc for group in shortcuts.values() if len(group) > 4 for pc in group}
    return Resumes(blocks, shortcuts, pages, predicted, stats, lower, verified_ret, compact=compact)


class StaticResumes(unittest.TestCase):
    def test_keep_loop_calls_continuations_and_exits_specialized(self):
        # An acyclic prologue, direct call, backward conditional and two RETs.
        plan = compiled('90 eb 00 e8 03 00 00 00 75 f9 c3 c3')
        self.assertEqual(len(plan.blocks), 5)
        self.assertEqual(compact_heads(plan.blocks, ()), {BASE})

    def test_no_interior(self):
        plan = compiled('c3')
        self.assertEqual(list(plan.emit('resume')), [])
        with TemporaryDirectory() as folder:
            root = Path(folder)
            self.assertEqual(list(plan.emit('r123', directory=root)), [])
            self.assertEqual(list(root.iterdir()), [])

    def test_binary_tables_match_inline_payloads(self):
        plan = compiled('b8 ff ff ff ff ba 07 00 00 00 90 9f 90 75 fd c3')
        _, sites, values, _ = plan._plan()
        pages, chunks = _index(sites)
        inline = '\n'.join(plan.emit('r123'))
        with TemporaryDirectory() as folder:
            root = Path(folder)
            source = '\n'.join(plan.emit('r123', directory=root))
            assembly = (root / 'resume_data.s').read_text()
            self.assertNotIn(r'\x', source)
            for name, data in dict(sites=sites, values=values, pages=pages, chunks=chunks).items():
                with self.subTest(name=name):
                    self.assertEqual((root / f'{name}.bin').read_bytes(), data)
                    self.assertIn(f'char {name}[]', inline)
                    self.assertIn(''.join(f'\\x{b:02x}' for b in data), inline)
                    self.assertIn(f'ps5_r123_{name}', source)
                    self.assertIn(f'{name}[{len(data) + 1}]', source)
                    self.assertRegex(assembly, rf'_ps5_r123_{name}:\s*\.incbin\s+"{name}\.bin"\s*\.byte\s+0\b')

    def test_empty_argument_table_keeps_terminator(self):
        # Five callers share a RET. Its prediction path has no literal operands.
        calls = b''.join(b'\xe8' + struct.pack('<i', disp) for disp in (21, 16, 11, 6, 1))
        plan = compiled((calls + b'\xc3\xc3').hex(), compact={BASE + len(calls) + 1})
        with TemporaryDirectory() as folder:
            root = Path(folder)
            source = '\n'.join(plan.emit('r123', directory=root))
            self.assertIn('m.recall(', source)
            self.assertEqual((root / 'values.bin').read_bytes(), b'')
            self.assertIn('values[1]', source)
            assembly = (root / 'resume_data.s').read_text()
            self.assertRegex(assembly, r'_ps5_r123_values:\s*\.incbin\s+"values\.bin"\s*\.byte\s+0\b')

    def test_compact_heads_bind_directly_in_ordinal_order(self):
        plan = compiled('eb 00 eb 00 eb 00 c3', compact={BASE + 2, BASE + 6})
        for name in ('r4096', 'r8192'):
            with self.subTest(name=name):
                lines = list(plan.emit(name))
                start = lines.index('static constexpr Block heads[] = {') + 1
                self.assertEqual(lines[start:lines.index('};', start)],
                                 [f'  b{BASE},', f'  {name},', f'  b{BASE + 4},', f'  {name},'])

    def test_linked_step_table_preserves_handler_order(self):
        plan = compiled('90 eb 00 c3', stats=True)
        base, sites, values, functions = plan._plan()
        # Function suffixes are names. Only insertion order gives site ordinals.
        renamed = dict(zip(functions, (9, 3)))
        unit = StringIO()
        with patch.object(plan, '_plan', return_value=(base, sites, values, renamed)) as build:
            handler = '\n'.join(plan.emit('r4096', step_unit=unit))
            build.assert_called_once()
        self.assertIn('  step9,\n  step3,\n};', unit.getvalue())
        self.assertIn('extern Block (*const steps[2])(Machine&, unsigned);', handler)
        self.assertIn('auto next = ps5_r4096_continuations::start(m);', handler)
        self.assertIn('[[clang::musttail]] return steps[row.body](m, pos);', handler)
        self.assertIn('[[clang::musttail]] return advance(m, pos + 1);', handler)

    def test_compact_singleton(self):
        plan = compiled('eb 00 c3', compact={BASE + 2})
        base, sites, _, _ = plan._plan()
        self.assertEqual(base, BASE)
        self.assertEqual(struct.unpack('<IIII', sites)[:2], (2, 1))
        source = '\n'.join(plan.emit('resume'))
        self.assertIn('std::popcount', source)
        self.assertIn('base + row.offset != m.pc || !m.enter(m.pc, row.bytes, 1)', source)

    def test_sparse_exact_rank(self):
        offsets = [0, 7, 8, 63, 64, 65, 511, 4095, 4096, 4098, (256 << 20) - 1]
        sites = b''.join(struct.pack('<IIII', offset, 1, 0, 0) for offset in offsets)
        pages, chunks = _index(sites)
        self.assertEqual(len(pages), 768 << 10)
        self.assertEqual(len(chunks), 12 * len({offset // 64 for offset in offsets}))

        def rank(table, index, key):
            if index is None or index >= len(table) // 12:
                return None
            mask, first = struct.unpack_from('<QI', table, index * 12)
            bit = 1 << (key % 64)
            if mask & bit:
                return first + (mask & (bit - 1)).bit_count()

        expected = dict(zip(offsets, range(len(offsets))))
        for offset in [*range(4100), 8192, (256 << 20) - 1, 256 << 20, (1 << 64) - 1]:
            chunk = rank(pages, offset // 4096, offset // 64)
            self.assertEqual(rank(chunks, chunk, offset), expected.get(offset))

    def test_offsets_constants_and_checked_gap(self):
        # Two MOVs share a function but write different registers and values.
        # LAHF is checked, so the first NOP ends the first compiled span.
        plan = compiled('b8 ff ff ff ff ba 07 00 00 00 90 9f 90 75 fd c3')
        base, sites, values, _ = plan._plan()
        self.assertEqual(base, BASE)
        rows = list(struct.iter_unpack('<IIII', sites))
        self.assertEqual([(pc, span) for pc, span, *_ in rows],
                         [(0, 11), (5, 6), (10, 1), (12, 3), (13, 2)])
        self.assertEqual(rows[0][2], rows[1][2])
        self.assertEqual(struct.unpack_from('<QQ', values, rows[0][3]), (0, 0xffffffff))
        self.assertEqual(struct.unpack_from('<QQ', values, rows[1][3]), (2, 7))
        # Both successors are linked, including the single-instruction RET.
        self.assertEqual(struct.unpack_from('<QQQQ', values, rows[-1][3]), (BASE+12, 1, BASE+15, 2))

    def test_fixed_page_and_indirect_service(self):
        fixed = compiled('48 8b 05 09 00 00 00 c3', pages=[BASE])
        self.assertIn('m.fixed_read<0x101000010ULL, true>()', '\n'.join(fixed.emit('resume')))
        source = '\n'.join(compiled('90 ff 25 08 00 00 00').emit('resume'))
        self.assertLess(source.index('m.memory.text(target)'), source.index('m.commit(target'))
        self.assertLess(source.index('m.commit(target'), source.index('if (m.owned) m.try_service'))

    def test_ret_shortcut_and_pivot(self):
        plan = compiled('90 e8 02 00 00 00 90 c3 90 c3', stats=True)
        _, sites, values, bodies = plan._plan()
        _, _, body, args = list(struct.iter_unpack('<IIII', sites))[-1]
        self.assertEqual(struct.unpack_from('<QQ', values, args), (BASE+6, 1))
        text = list(bodies)[body]
        self.assertLess(text.index('m.read<8>(regs[4]'), text.index('target =='))
        self.assertLess(text.index('target =='), text.index('m.memory.text(target)'))
        self.assertIn('m.refuse(m.pc, m.left)', text)
        self.assertEqual(text.count('m.transfer(false)'), 1)
        self.assertGreater(text.index('m.transfer(false)'), text.index('m.memory.text(target)'))
        source = '\n'.join(plan.emit('resume'))
        self.assertEqual(source.count('m.transfer(true)'), 1)
        self.assertEqual(source.count('resume_steps'), 1)
        clean = '\n'.join(compiled('90 e8 02 00 00 00 90 c3 90 c3').emit('resume'))
        self.assertNotIn('m.transfer(', clean)
        self.assertNotIn('resume_steps', clean)


if __name__ == '__main__':
    unittest.main()
