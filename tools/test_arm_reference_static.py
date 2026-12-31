"""End-to-end private record format using an entirely synthetic image."""
import gzip
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import arm_native
import arm_prebuild as pre
import reference_static as ref


class StaticReference(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.build = self.root / 'build'
        self.build.mkdir()
        (self.build / 'ps5_native_text').touch()
        self.left, self.right = self.root / 'left', self.root / 'right'
        self.options = SimpleNamespace(reference=self.left, candidate=self.right, control=None)
        # Both arms target exact instruction boundaries. The final trap is
        # discovered but must never appear in an executable span.
        base = 0x101000000
        files = [self.root / name for name in ('image', 'callbacks', 'tables', 'seeds')]
        self.image = pre.Library(base, base, 'a' * 64, *files)
        self.image.image.write_bytes(bytes.fromhex('48 83 c0 01 75 fa 0f 0b'))
        self.image.seeds.write_text('test none\n')
        self.image.callbacks.touch()
        self.image.tables.touch()

    def record(self, output, retained=None):
        args = SimpleNamespace(output=output, retained=retained, wait=0, source=self.image.image,
                               build_dir=self.build)
        with patch.object(ref, 'host_lock', return_value=tempfile.TemporaryFile()), \
                patch.object(ref.subprocess, 'check_output', return_value='a' * 40), \
                patch.object(ref, 'extract', return_value=([self.image], 'fixture')):
            return ref.capture(args)['counts'][0]

    def test_equivalent_revision_and_retained_control(self):
        pre.generate_images(self.root / 'program.hpp', self.image.image, self.image.base,
                            self.image.entry, False, (), {}, [])
        counts = self.record(self.left, self.root)
        self.assertEqual([counts[k] for k in ('decoded', 'lowered', 'checked', 'ud2', 'sites')],
                         [3, 2, 1, 1, 2])
        self.assertEqual(ref.read(self.left)['retained']['entries.o'], pre.digest(self.root / 'entries.o'))
        self.record(self.right)
        doc = ref.read(self.right)
        doc['revision'] = 'f' * 40
        (self.right / 'manifest.json').write_text(json.dumps(doc))
        self.assertEqual(ref.compare(self.options)['status'], 'match')
        with self.assertRaises(FileExistsError):
            self.record(self.left)
        for name in ('spans.bin', 'span_data.s', 'spans.o', 'entries.o'):
            path = self.root / name
            data = path.read_bytes()
            path.write_bytes(data[:-1])
            with self.assertRaisesRegex(ref.Difference, 'retained (span|entries)'):
                self.record(self.root / ('corrupt-' + name), self.root)
            path.write_bytes(data)
        obj = self.root / 'spans.o'
        data = obj.read_bytes()
        for i in (312, 320, 328, 336, 340, data.index(b'_ps5_spans_')):
            obj.write_bytes(data[:i] + bytes([data[i] ^ 1]) + data[i+1:])
            with self.assertRaisesRegex(ref.Difference, 'retained span descriptors'):
                self.record(self.root / f'corrupt-span-{i}', self.root)
        obj.write_bytes(data)
        obj = self.root / 'entries.o'
        data = obj.read_bytes()
        for key, offset in [('pc', 312), ('addend', 320), ('target', data.index(b'ERNS1_7MachineE'))]:
            obj.write_bytes(data[:offset] + bytes([data[offset] ^ 1]) + data[offset+1:])
            with self.assertRaisesRegex(ref.Difference, 'retained entries'):
                self.record(self.root / ('corrupt-' + key), self.root)
        obj.write_bytes(data)
        owner = self.root / 'program.hpp'
        owner.write_text(owner.read_text().replace('_ps5_spans', '_ps5_wrong', 1))
        with self.assertRaisesRegex(ref.Difference, 'retained owner'):
            self.record(self.root / 'corrupt', self.root)

    def test_retained_unit_includes_are_provenance_only(self):
        pre.generate_images(self.root / 'program.hpp', self.image.image, self.image.base,
                            self.image.entry, False, (), {}, [])
        units = sorted(self.root.glob('image*.hpp'))
        self.assertEqual(len(units), 2)
        includes = [unit.with_suffix('.inc') for unit in units]
        (self.root / 'image99.inc').touch()  # Unrelated to either compiler input.
        self.record(self.left, self.root)
        retained = ref.read(self.left)['retained']
        self.assertEqual([(name, digest) for name, digest in retained.items() if name.endswith('.inc')],
                         [(path.name, pre.digest(path)) for path in includes])

        includes[0].unlink()
        with self.assertRaises(FileNotFoundError):
            self.record(self.root / 'missing', self.root)

        # The older layout included shared.hpp directly from each ordinary unit.
        for unit, include in zip(units, includes):
            unit.write_text(unit.read_text().replace(include.name, 'shared.hpp'))
            include.unlink(missing_ok=True)
        self.record(self.right, self.root)
        self.assertFalse(any(name.endswith('.inc') for name in ref.read(self.right)['retained']))
        self.assertEqual(ref.compare(self.options)['status'], 'match')

    def test_retained_callback_must_match_evidence(self):
        # Jump to LEA RDI, [target], call through a declared atexit slot.
        base = self.image.base
        self.image.image.write_bytes(bytes.fromhex('eb00 488d3d07000000 ff1501000000 c3 c3'))
        self.image.callbacks.write_text(f'{base + 16} atexit\n')
        owner = self.root / 'program.hpp'
        pre.generate_images(owner, self.image.image, base, base, False, (), {}, [])
        self.assertIn('Callback::Kind::atexit', owner.read_text())
        self.record(self.left, self.root)
        owner.write_text(owner.read_text().replace('Kind::atexit', 'Kind::qsort'))
        with self.assertRaisesRegex(ref.Difference, 'retained owner'):
            self.record(self.right, self.root)

    def test_first_difference_even_with_equal_counts(self):
        self.record(self.left)
        self.record(self.right)
        for name, index, field, replacement in (
                ('decode', 0, 3, []),                  # operands
                ('decode', 1, 12, 'reverse'),         # branch arms
                ('decode', 2, 8, 'int3'),             # checked exit kind
                ('decode', 2, 0, self.image.base+7),   # checked exit PC
                ('variants', 0, 1, 'absent-variant'),
                ('resumes', 0, 1, 1)):                 # short-budget guard
            with self.subTest(stream=name, index=index, field=field):
                with gzip.open(self.left / '0' / (name + '.gz')) as file:
                    rows = list(map(json.loads, file))
                row = rows[index]
                row[field] = row[field][::-1] if replacement == 'reverse' else replacement
                path = self.right / '0' / (name + '.gz')
                path.unlink()
                metadata = ref.write_stream(self.right / '0', name, rows)
                doc = ref.read(self.right)
                doc['images'][0]['streams'][name] = metadata
                (self.right / 'manifest.json').write_text(json.dumps(doc))
                with self.assertRaisesRegex(ref.Difference, f'image 0, {name} record {index+1} differs'):
                    ref.compare(self.options)
                path.write_bytes((self.left / '0' / path.name).read_bytes())
                (self.right / 'manifest.json').write_bytes((self.left / 'manifest.json').read_bytes())

    def test_head_storage_order_is_incidental(self):
        self.image.image.write_bytes(bytes.fromhex('75 02 eb 02 eb 00 ff e0'))
        inventory = arm_native.inventory

        def reversed_heads(*args, **kwargs):
            blocks, spans, seen = inventory(*args, **kwargs)
            self.assertGreater(len(blocks), 1)
            return dict(reversed(blocks.items())), spans, seen

        self.record(self.left)
        with patch.object(arm_native, 'inventory', reversed_heads):
            self.record(self.right)
        self.assertEqual(ref.compare(self.options)['status'], 'match')

    def test_no_cutoffs_or_changed_controls(self):
        counts = self.record(self.left)
        for key in ('invalid', 'skipped', 'capped', 'unsupported'):
            with self.assertRaisesRegex(ref.Difference, key):
                ref.validate(dict(counts, **{key: 1}))
        for name in ref.PINS:
            with self.assertRaisesRegex(ref.Difference, 'control changed'):
                ref.validate(counts, name)
        with self.assertRaisesRegex(ref.Difference, 'duplicate'):
            ref.write_stream(self.root, 'variants', [(1, 'bridge'), (1, 'bridge')])

    def test_damaged_or_partial_capture(self):
        with self.assertRaisesRegex(ref.Difference, 'outside the build'):
            self.record(self.build / 'private')
        self.record(self.left)
        self.record(self.right)
        manifest = self.right / 'manifest.json'
        doc = ref.read(self.right)
        manifest.write_text(json.dumps(dict(doc, compiler={})))
        with self.assertRaisesRegex(ref.Difference, 'provenance'):
            ref.compare(self.options)
        manifest.write_text(json.dumps(doc))
        stream = self.right / '0/resumes.gz'
        with gzip.open(stream, 'wb') as f:
            f.write(b'')
        with self.assertRaisesRegex(ref.Difference, 'resumes record 1'):
            ref.compare(self.options)


if __name__ == '__main__':
    unittest.main()
