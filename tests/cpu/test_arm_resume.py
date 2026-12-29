"""Check shared continuation data against small, independently decoded images."""
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import continuations, inventory, lower, verified_ret
from arm_resume import Resumes
from arm_static import discover


BASE = 0x101000000


def compiled(raw, *, pages=(), stats=False):
    rows = discover(bytes.fromhex(raw), BASE, BASE)
    blocks, _, _ = inventory(rows, len(rows))
    shortcuts = continuations(blocks)
    predicted = {pc for group in shortcuts.values() if len(group) > 4 for pc in group}
    return Resumes(blocks, shortcuts, pages, predicted, stats, lower, verified_ret)


class StaticResumes(unittest.TestCase):
    def test_no_interior(self):
        self.assertEqual(list(compiled('c3').emit('resume')), [])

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
        self.assertLess(text.index('m.read(regs[4]'), text.index('target =='))
        self.assertLess(text.index('target =='), text.index('m.memory.text(target)'))
        self.assertIn('m.refuse(m.pc, m.left)', text)
        self.assertEqual('\n'.join(plan.emit('resume')).count('++m.links->tails'), 1)


if __name__ == '__main__':
    unittest.main()
