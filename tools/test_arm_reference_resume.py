"""Generated fixtures for the offline continuation reader."""
from pathlib import Path
from struct import Struct, pack_into
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from arm_native import continuations, inventory, lower, verified_ret
from arm_prebuild import generate_images
from arm_resume import Resumes
from reference_resume import records


BASE = 0x101000000
SITE = Struct('<IIII')
# Two MOVs share a body. UD2 separates the first block from a loop and RET.
SAMPLE = 'b8 ff ff ff ff ba 07 00 00 00 90 0f 0b 90 75 fd c3'


def compiled(raw=SAMPLE, compact=()):
    blocks, _, _ = inventory([dict(pc=BASE, hex=raw, sources=['entry'])], 1)
    return Resumes(blocks, continuations(blocks), (), (), False, lower, verified_ret, compact)


class ResumeRecords(unittest.TestCase):
    def test_read_only_same_revision_pin(self):
        raw = '90 eb 00 c3'
        plan = compiled(raw)
        expected = list(records(plan, {}))
        with TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'image').write_bytes(bytes.fromhex(raw))
            (root / 'callbacks').touch()
            (root / 'tables').touch()
            generate_images(root / 'program.hpp', root / 'image', BASE, BASE, False, (), {}, [])

            def read():
                return list(records(plan, {}, directory=root, image_base=BASE))

            with patch.object(plan, '_plan', wraps=plan._plan) as build:
                self.assertEqual(read(), expected)
                build.assert_called_once()
            unit = root / 'image0.hpp'
            original = unit.read_text()
            first = f'  b{BASE},'
            second = f'  b{BASE+3},'
            for corrupt in (original.replace(first, second), original.replace(second, first),
                            original.replace(first, ''), original + '};\n'):
                unit.write_text(corrupt)
                with self.assertRaisesRegex(ValueError, 'retained'):
                    read()
                self.assertEqual(unit.read_text(), corrupt)
            unit.write_text(original)
            unit = root / 'image1.hpp'
            original = unit.read_text()
            for corrupt in (original.replace('  step0,', '  step1,'),
                            original.replace('  step1,', ''), original + '};\n',
                            original.replace('step0(Machine&, unsigned)', 'step0(Machine&, int)')):
                unit.write_text(corrupt)
                with self.assertRaisesRegex(ValueError, 'retained'):
                    read()
                self.assertEqual(unit.read_text(), corrupt)
            unit.write_text(original)
            handler = root / 'resumes.hpp'
            original = handler.read_text()
            handler.write_text(original.replace('steps[2]', 'steps[3]'))
            with self.assertRaisesRegex(ValueError, 'retained'):
                read()
            handler.write_text(original)
            for name in ('sites.bin', 'values.bin', 'pages.bin', 'chunks.bin', 'resumes.hpp', 'resume_data.s'):
                path = root / name
                data = path.read_bytes()
                corrupt = data[:-1] + bytes([data[-1] ^ 1])
                path.write_bytes(corrupt)
                with self.subTest(name=name), self.assertRaisesRegex(ValueError, 'retained'):
                    read()
                self.assertEqual(path.read_bytes(), corrupt)
                path.write_bytes(data)

    def test_bindings_and_guards(self):
        counts = {}
        rows = list(records(compiled(), counts))
        self.assertEqual(counts, dict(sites=5, bodies=4))
        self.assertEqual([(pc - BASE, span) for pc, span, *_ in rows],
                         [(0, 11), (5, 6), (10, 1), (13, 3), (14, 2)])
        self.assertEqual(rows[0][2], rows[1][2])
        self.assertEqual(rows[0][3:], ((0, 0xffffffff), BASE + 5, None))
        self.assertEqual(rows[1][3:], ((2, 7), BASE + 10, None))
        # Both the commit PC and actual linked target, in condition order.
        self.assertEqual(rows[-1][3], (BASE + 13, BASE + 13, BASE + 16, BASE + 16))
        self.assertEqual(list(records(compiled('c3'), {})), [])
        singleton, = records(compiled('c3', compact={BASE}), {})
        self.assertEqual(singleton[1], 1)

    def test_equivalent_storage(self):
        plan = compiled()
        expected = list(records(plan, {}))
        # Relocate operand storage, reorder both pointer tables and rename
        # the handlers without changing which bodies and heads are reached.
        plan.ordinals = {pc: i for i, pc in enumerate(reversed(plan.blocks))}
        base, sites, values, bodies = plan._plan()
        # The two MOVs now store the immediate before the register.
        mov = next(iter(bodies))
        swapped = mov.replace('args[0]', 'tmp').replace('args[1]', 'args[0]').replace('tmp', 'args[1]')
        bodies = {swapped if b == mov else b: n for b, n in bodies.items()}
        pack_into('<QQQQ', values, 0, 0xffffffff, 0, 7, 2)
        moved = b''.join(SITE.pack(pc, span, len(bodies)-1-step, offset+8)
                         for pc, span, step, offset in SITE.iter_unpack(sites))
        renamed = {body: i + 10 for i, body in enumerate(reversed(bodies))}
        plan._plan = lambda: (base, moved, bytes(8) + values, renamed)
        self.assertEqual(list(records(plan, {})), expected)

    def test_equal_counts_do_not_mask_changed_operands_links_or_bodies(self):
        plan = compiled()
        expected = list(records(plan, {}))
        base, sites, values, bodies = plan._plan()
        plan._plan = lambda: (base, sites, values, bodies)
        # The branch still commits the right addresses, but jumps to the
        # wrong native heads. No preceding site should be reported changed.
        pack_into('<QQQ', values, len(values) - 24, 2, BASE + 16, 1)
        changed = list(records(plan, {}))
        self.assertEqual(changed[:-1], expected[:-1])
        self.assertNotEqual(changed[-1][3], expected[-1][3])
        pack_into('<Q', values, 8, 5)
        self.assertNotEqual(next(records(plan, {}))[3], expected[0][3])
        bodies = {body.replace('mask(32)', 'mask(16)'): n for body, n in bodies.items()}
        self.assertNotEqual(next(records(plan, {}))[2], expected[0][2])

    def test_short_slice_and_fault(self):
        plan = compiled('90 48 8b 07 c3')
        nop, load, ret = records(plan, {})
        self.assertEqual(nop[-2:], (BASE + 1, None))
        self.assertEqual(load[-2:], (BASE + 4, 1))
        self.assertEqual(ret[-2:], (None, 2))
        emit = Resumes.emit

        def changed(self, name):
            for line in emit(self, name):
                yield line.replace('if (!m.left)', 'if (m.left < 2)')

        with patch.object(Resumes, 'emit', changed), self.assertRaisesRegex(ValueError, 'budget'):
            list(records(plan, {}))
        base, sites, values, bodies = plan._plan()
        bodies = {b.replace('m.refuse(m.pc, m.left)', 'm.refuse(m.pc, 0)'): n for b, n in bodies.items()}
        plan._plan = lambda: (base, sites, values, bodies)
        with self.assertRaisesRegex(ValueError, 'fault'):
            list(records(plan, {}))

    def test_bad_site_or_unbound_target(self):
        plan = compiled()
        base, sites, values, bodies = plan._plan()
        plan._plan = lambda: (base, sites, values, bodies)
        pack_into('<Q', values, len(values) - 8, len(plan.blocks))
        with self.assertRaisesRegex(ValueError, 'head'):
            list(records(plan, {}))
        sites = sites[:-SITE.size]
        with self.assertRaisesRegex(ValueError, 'site'):
            list(records(plan, {}))
        pack_into('<I', sites, 4, 1)
        with self.assertRaisesRegex(ValueError, 'span'):
            next(records(plan, {}))


if __name__ == '__main__':
    unittest.main()
