"""Synthetic CLI checks for private N0 startup extension, without a guest or compiler."""
import contextlib
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native
import native_warm


def entries(header):
    table = header.split('static constexpr Entry entries[] = {', 1)[1].split('};', 1)[0]
    pcs = [int(pc, 16) for pc in re.findall(r'\{(0x[0-9a-f]+)ULL, [br]\d+\}', table)]
    if not pcs or len(set(pcs)) != len(pcs):
        raise AssertionError('empty or duplicate entry table')
    return set(pcs)


def spans(header):
    arrays = {i: bytes(map(int, data.split(','))) for i, data in re.findall(
        r'static constexpr uint8_t bytes_(\d+)\[\] = \{([\d,]+)\};', header)}
    return {int(pc, 16): arrays[i] for pc, i in re.findall(
        r'\{(0x[0-9a-f]+)ULL, bytes_(\d+)\}', header)}


class Startup(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.path = self.root / 'n0-sites.tsv'
        self.serial = 0
        self.profile = ['--profile', self.root]
        self.warm = ['--warm-sites', self.path]
        self.extended = [*self.profile, *self.warm, '--include-startup']

    def evidence(self, sites, reduced=(0,)):
        self.path.write_text(''.join(f'{j}\t{pc}\t{n}\t{raw}\n'
                                     for j, (pc, n, raw) in enumerate(sites)))
        rows = [dict(id=j, pc=sites[j][0], insns=sites[j][1], hex=sites[j][2],
                     retired=100-rank) for rank, j in enumerate(reduced)]
        (self.root / 'blocks.jsonl').write_text(''.join(json.dumps(row)+'\n' for row in rows))
        return rows

    def cli(self, *args, error=False):
        self.serial += 1
        out = self.root / f'program{self.serial}.hpp'
        argv = [arm_native.__file__, *map(str, args), '--output', str(out)]
        with patch.object(sys, 'argv', argv), contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            saved = os.umask(0o077)
            try:
                if error:
                    with self.assertRaises((ValueError, SystemExit)) as failure:
                        arm_native.main()
                    if isinstance(failure.exception, SystemExit):
                        self.assertEqual(failure.exception.code, 2)
                    self.assertFalse(out.exists())
                    return
                arm_native.main()
            finally:
                os.umask(saved)
        self.assertEqual(out.stat().st_mode & 0o077, 0)
        return out.read_text()

    def test_legacy_raw_and_warm_unchanged(self):
        self.evidence([(4096, 2, '90c3'), (8192, 1, '90')])
        raw = self.root / 'raw'
        raw.write_bytes(bytes.fromhex('90c3'))
        ordinary = self.cli(*self.profile)
        self.assertEqual(self.cli('--raw', raw, '--base', '4096'), ordinary)
        self.assertEqual(entries(ordinary), {4096})
        self.assertEqual(spans(ordinary), {4096: raw.read_bytes()})
        warm = self.cli(*self.profile, *self.warm)
        self.assertEqual(warm, '#define PS5_ARM_WARM_SITES 1\n'
                               'static constexpr uint64_t warm_sites[] = {\n  0x2000ULL,\n};\n' + ordinary)
        extended = self.cli(*self.extended)
        self.assertEqual(entries(extended), {4096, 8192})
        self.assertEqual(spans(extended), {4096: raw.read_bytes(), 8192: b'\x90'})
        self.assertEqual(extended.split('// Generated')[0], warm.split('// Generated')[0])
        self.assertEqual(self.cli(*self.extended), extended)

    def test_decode_count_and_publication(self):
        # Accept complete exact shapes only. A trailing prefix after a
        # valid instruction is still incomplete even if the count agrees.
        rows = self.evidence([(4096, 1, '90'), (8192, 2, '4889c8c3'), (12288, 1, '9090'),
                              (16384, 2, '90'), (20480, 1, '9048'), (24576, 1, '488b'),
                              (28672, 2, 'cc90'), (32768, 0, ''), (36864, 0, '90'),
                              (8192, 2, '4889c8c3'), (4096, 1, '90'), (5120, 1, '90')])
        extra = []
        self.assertEqual(native_warm.hints(self.path, rows, startup=extra),
                         native_warm.hints(self.path, rows))
        self.assertEqual(extra, [dict(pc=8192, insns=2, hex='4889c8c3', retired=0),
                                 dict(pc=5120, insns=1, hex='90', retired=0)])
        code = self.cli(*self.extended)
        self.assertEqual(spans(code), {4096: b'\x90', 8192: bytes.fromhex('4889c8c3'), 5120: b'\x90'})

    def test_unsupported_and_memory_fault_boundaries(self):
        # A supported prefix must side-exit at UD2. The later NOP can
        # still be an independent entry. A LOCK operation stays outside
        # native coverage. The load can fault after one completed NOP.
        self.evidence([(4096, 1, '90'), (8192, 3, '900f0b90'),
                       (12288, 1, 'f00107'), (16384, 2, '90488b07')])
        code = self.cli(*self.extended)
        self.assertEqual(spans(code), {4096: b'\x90', 8192: b'\x90', 8195: b'\x90',
                                       16384: bytes.fromhex('90488b07')})
        self.assertIn(8195, entries(code))
        self.assertNotIn(8193, entries(code))
        self.assertIn('m.commit(0x2001ULL, budget - 1)', code)
        self.assertIn('m.refuse(0x4001ULL, budget - 1)', code)

    def test_hot_entries_and_budget(self):
        # Previously separated hot starts become interior instructions
        # when the supplemental bytes fill the gap. Every old resume PC
        # must still appear. The limit applies to ranked reduced rows.
        self.evidence([(4098, 2, '4889c890'), (4101, 1, '90'), (4104, 1, 'c3'),
                       (5000, 1, '90'), (4096, 2, '9090'), (4102, 2, '9090'),
                       (5000, 1, '90'), (6000, 1, 'c3')], reduced=(0, 1, 2, 3))
        old = self.cli(*self.profile, '--blocks', '3')
        new = self.cli(*self.extended, '--blocks', '3')
        self.assertEqual(entries(old), {4098, 4101, 4104})
        self.assertTrue(entries(old) <= entries(new))
        self.assertIn(6000, entries(new))
        self.assertNotIn(5000, entries(new))
        self.assertNotIn(5000, spans(new))

    def test_conflicting_evidence(self):
        for sites, reduced in [
                ([(4096, 1, '90'), (4096, 1, 'c3')], (0,)),
                ([(4096, 1, '90'), (8192, 2, '9090'), (8193, 1, 'c3')], (0,)),
                ([(4096, 1, '90'), (8192, 1, '90'), (8192, 1, 'c3')], (0, 1)),
                ([(4096, 1, '90'), (4096, 1, 'cc')], (0,)),
                ([(4096, 1, '90'), (4096, 1, '48')], (0,)),
                # Same bytes, inconsistent instruction boundaries.
                ([(4096, 1, '4889c8'), (4097, 1, '89c8')], (0,)),
                ([(4096, 1, '90'), (8192, 1, '4889c8'), (8193, 1, '89c8')], (0, 1)),
                ([(4096, 1, '90'), (8193, 1, '89c8'), (8192, 1, '4889c8')], (0,))]:
            with self.subTest(sites=sites):
                self.evidence(sites, reduced)
                self.cli(*self.extended, '--blocks', '1', error=True)

    def test_added_branch_preserves_interior_resume(self):
        # A newly discovered direct edge splits the hot block. The final
        # RET was an implicit resume, without a separate N0 record.
        jump = b'\xe9' + (4097 - (12288 + 5)).to_bytes(4, 'little', signed=True)
        self.evidence([(4096, 3, '9090c3'), (4097, 2, '90c3'),
                       (12288, 1, jump.hex())], reduced=(0, 1))
        before = self.cli(*self.profile)
        after = self.cli(*self.extended)
        self.assertEqual(entries(before), {4096, 4097, 4098})
        self.assertEqual(entries(after), entries(before) | {12288})
        self.assertEqual(spans(after), {4096: bytes.fromhex('9090c3'), 12288: jump})

    def test_moved_block_cut(self):
        # Filling a leading byte shifts the automatic 64-instruction cut.
        # The old second block is still reachable as a resume entry.
        self.evidence([(4097, 65, '90'*65), (4096, 1, '90')])
        before = entries(self.cli(*self.profile))
        after = entries(self.cli(*self.extended))
        self.assertEqual(before, {4097, 4161})
        self.assertTrue(before <= after)
        self.assertIn(4096, after)
        self.assertIn(4160, after)

    def test_same_pc_longer_shape_without_warm_hint(self):
        # A repeated first address is not a fallback hint. Its new
        # verified suffix can still contribute to compiled coverage.
        self.evidence([(4096, 1, '90'), (4096, 2, '90c3'), (4096, 2, '90c3')])
        header = self.cli(*self.extended)
        self.assertNotIn('PS5_ARM_WARM_SITES', header)
        self.assertEqual(spans(header), {4096: bytes.fromhex('90c3')})

    def test_unselected_row_identity(self):
        self.evidence([(4096, 1, '90'), (8192, 1, 'c3')], reduced=(0, 1))
        self.path.write_text(self.path.read_text().replace('8192', '8200'))
        self.cli(*self.extended, '--blocks', '1', error=True)

    def test_empty_gameplay_cut(self):
        self.evidence([(4096, 1, '0f0b'), (8192, 1, '90')])
        self.cli(*self.profile, error=True)
        self.assertEqual(entries(self.cli(*self.extended)), {8192})
        self.evidence([(4096, 1, '0f0b'), (8192, 1, '0f0b')])
        self.cli(*self.extended, error=True)

    def test_arguments(self):
        self.evidence([(4096, 1, '90')])
        raw = self.root / 'raw'
        raw.write_bytes(b'\x90')
        self.cli(*self.profile, '--include-startup', error=True)
        self.cli('--raw', raw, '--base', '4096', '--include-startup', error=True)
        self.cli('--raw', raw, '--base', '4096', *self.warm, '--include-startup', error=True)
        self.cli(*self.extended, '--blocks', '0', error=True)


if __name__ == '__main__':
    unittest.main()
