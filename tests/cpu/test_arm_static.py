"""Reachability and inventory tests using synthetic x86-64 bytes only."""
from itertools import chain, repeat
from io import BytesIO
from pathlib import Path
import hashlib
import json
import sys
import unittest
import weakref
from unittest.mock import patch
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native
from arm_native import candidates, continuations, emit, inventory
from native_warm import StartupText
from arm_pointers import Callback
from arm_static import discover
from audit_static_candidates import audit
import arm_prebuild
from capstone.x86_const import X86_INS_CALL
from fex_regions_aot import LIMIT, valid_text_range


BASE = 0x1000


class StaticProgram(unittest.TestCase):
    def rows(self, hexcode, **kwargs):
        return discover(bytes.fromhex(hexcode), BASE, BASE, **kwargs)

    def test_policy_and_trap_are_distinct_checked_exits(self):
        # A duplicated publication cannot double count either checked site.
        rows = self.rows('90 0fa2 90 0f0b 90')
        stats = {}
        blocks, spans, _ = inventory(rows * 2, 2, stats=stats)
        self.assertEqual(stats, dict(lowered=2, cpuid=1, ud2=1, unsupported=0))
        self.assertEqual(set(blocks), {BASE, BASE + 3})
        self.assertEqual(spans, [(BASE, b'\x90'), (BASE + 3, b'\x90')])
        self.assertEqual(blocks[BASE][0][2], [BASE+1])
        self.assertEqual(blocks[BASE+3][0][2], [BASE+4])

    def test_checked_controls_split_native_spans(self):
        forms = {'int': 'cd03', 'int3': 'cc', 'hlt': 'f4', 'xgetbv': '0f01d0',
                 'monitorx': '0f01fa', 'mwaitx': '0f01fb',
                 'sha256rnds2': '0f38cbca', 'sha256msg1': '0f38ccca', 'sha256msg2': '0f38cdca'}
        rows = [dict(pc=BASE+16*k, hex='90'+raw+'90', retired=1)
                for k, raw in enumerate(forms.values())]
        stats = {}
        blocks, spans, _ = inventory(rows*2, 2*len(rows), stats=stats)
        self.assertEqual([stats[m] for m in forms], [1]*len(forms))
        self.assertEqual((stats['unsupported'], stats['lowered']), (0, 2*len(forms)))
        self.assertTrue(all(data == b'\x90' for _, data in spans))
        for row in rows:
            pc = row['pc']
            self.assertNotIn(pc+1, blocks)
            self.assertIn(pc + len(row['hex'])//2 - 1, blocks)

    def test_provider_snapshot_counts(self):
        data = b'\x90' * 8191 + b'\xc3'
        for roots, expected in [(None, [128]), ([], [128]), ('callback', [128]),
                                ([(0, 'entry')], [128]),
                                ([(len(data), 'outside')], [128]),
                                ([(0, 'extra')], [128, 128]), ([(3, 'late')], [128, 129])]:
            with self.subTest(roots=roots):
                snapshots, rounds = [], []

                def record(frame, event, result):
                    if event == 'return' and frame.f_code.co_name == 'snapshot':
                        snapshots.append((len(result), sum(len(r['hex']) for r in result)))

                def provider(data, base, rows):
                    rounds.append(len(rows))
                    if roots == 'callback':
                        rows.callbacks[0].add(Callback('qsort', 0, 1))
                        return []
                    return roots

                previous = sys.getprofile()
                try:
                    sys.setprofile(record)
                    rows = discover(data, BASE, BASE, providers=() if roots is None else (provider,))
                finally:
                    sys.setprofile(previous)
                self.assertEqual(snapshots, [(n, 16384) for n in expected])
                self.assertEqual(rounds, [] if roots is None else expected)
                self.assertEqual(''.join(r['hex'] for r in rows), data.hex())
                if roots == 'callback':
                    self.assertEqual(rows[0]['callbacks'], (Callback('qsort', 0, 1),))
                if roots == [(0, 'extra')]:
                    self.assertEqual(rows[0]['sources'], ('entry', 'extra'))
                if roots == [(3, 'late')]:
                    self.assertEqual([r['pc']-BASE for r in rows[:3]], [0, 3, 67])

    def test_only_converged_callback_facts_survive(self):
        for roots, rounds in [([], 1), ([(1, 'invalid')], 1), ([(0, 'extra')], 2)]:
            seen = []

            def provider(data, base, rows):
                fact = Callback('qsort', 0, len(seen))
                seen.append(fact)
                rows.callbacks[0].add(fact)
                return roots

            stats = {}
            rows = self.rows('c3 0f', providers=[provider], stats=stats)
            self.assertEqual(len(seen), rounds)
            self.assertEqual(rows[0]['callbacks'], (seen[-1],))
            self.assertEqual(stats['invalid'], int(roots == [(1, 'invalid')]))

    def test_provider_caps_discard_callback_facts(self):
        def provider(data, base, rows):
            rows.callbacks[0].add(Callback('qsort', 0, 1))
            return [(len(rows), 'next')]

        for limit, count in [(1, 1), (2, 2), (None, 9)]:
            stats = {}
            rows = self.rows('c3 ' * 10, limit=limit, providers=[provider], stats=stats)
            self.assertEqual((len(rows), stats['decoded'], stats['capped']), (count, count, 1))
            self.assertNotIn('callbacks', rows[0])

    def test_providers_share_reachable_snapshot(self):
        image = bytes.fromhex('90 90 c3 cc ff e0 cc 31 c0 c3')
        seen = []

        def pointers(data, base, rows):
            self.assertEqual((data, base), (image, BASE))
            with self.assertRaises(TypeError):
                rows[0]['pc'] = 0
            seen.append(len(rows))
            return [(4, 'pointer'), (1, 'callback')]

        def tables(data, base, rows):
            return [(7, 'table')] if any(r['hex'] == 'ffe0' for r in rows) else []

        def run(*providers):
            return discover(image, BASE, BASE, seeds=[(1, 'symbol')]*2, providers=providers)

        rows = run(pointers, tables)
        self.assertEqual(seen, [2, 3, 4])
        self.assertEqual(rows, run(tables, pointers))
        self.assertEqual(rows[1]['sources'], ('callback', 'symbol'))
        self.assertEqual([r['pc']-BASE for r in rows], [0, 1, 4, 7])
        self.assertTrue(all(c.weight is None for c in candidates(rows, 1)[1]))
        self.assertEqual(set(inventory(rows, 1)[0]), {r['pc'] for r in rows})

    def test_terminal_branch_follows_late_split(self):
        rounds = []

        def provider(data, base, rows):
            rounds.append({r['pc']-base: r['branch'] for r in rows})
            return [(1, 'late')]

        rows = self.rows('90 e8 00 00 00 00 ff d0 c3', providers=(provider,))
        direct, indirect = (X86_INS_CALL, BASE+6), (X86_INS_CALL, None)
        self.assertEqual(rounds, [{0: direct, 6: indirect, 8: None},
                                  {0: None, 1: direct, 6: indirect, 8: None}])
        self.assertTrue(all('branch' not in r for r in rows))

    def test_optional_starts_preserve_existing_boundaries(self):
        stats = {}
        rows = self.rows('b8 01 00 00 00 c3 eb f9', stats=stats,
                         seeds=[(1, 'inside'), (-1, 'below'), (8, 'above'), (6, 'bad-edge')])
        self.assertEqual([r['hex'] for r in rows], ['b801000000c3'])
        self.assertEqual(stats['skipped'], 4)
        for seed in [(True, 'bad'), (0, '')]:
            with self.assertRaises(ValueError):
                self.rows('c3', seeds=[seed])
        self.assertEqual(len(self.rows('c3 c3', seeds=[(1, 'extra')], limit=1, stats=stats)), 1)
        self.assertTrue(stats['capped'])

    def test_trained_static_parity(self):
        data = bytes.fromhex('e8 03 00 00 00 90 c3 cc 31 c0 c3')
        static = discover(data, BASE, BASE)
        trained = [dict(pc=BASE+8, hex=data[8:].hex(), retired=3),
                   dict(pc=BASE, hex=data[:7].hex(), retired=7)]
        with TemporaryDirectory() as folder:
            rx = Path(folder) / 'rx'
            rx.write_bytes(data)
            image = StartupText(str(BASE), rx)
            def plan(rows):
                blocks, spans, _ = inventory(rows, len(rows), image=image)
                return ([(pc, [(i.address, i.size, edges) for i, _, edges, _ in seq])
                         for pc, seq in blocks.items()], spans, continuations(blocks))
            self.assertEqual(plan(static), plan(trained))
            self.assertEqual(plan(static)[2], {BASE+10: {BASE+5}})
            base, shapes = candidates(trained + [dict(trained[0], retired=1)], 3, image=image)
            self.assertEqual(base, BASE)
            self.assertEqual([(s.offset, s.weight) for s in shapes], [(0, 7), (8, 3)])
            for pc in (BASE-1, BASE, BASE+len(data)):
                with self.assertRaises(ValueError):
                    inventory([dict(pc=pc, hex='90', retired=1)], 1, image=image)

    def test_scalar_reload_publication(self):
        def render(middle, split=False):
            rows = self.rows('c57b1006 ' + middle + ' c57a1007 c3')
            return '\n'.join(emit(*inventory(rows, len(rows)), resume_all=split))

        # A scalar store and a load to another register preserve the proof.
        self.assertIn('m.load_vec<4, false>', render('c57b1107 c5fa1006'))
        self.assertIn('m.load_vec<4, Resume>', render('90', split=True))
        # Full-width writes, legacy SSE, a VEX register merge, FXRSTOR and
        # independent block entry all require a complete new publication.
        for middle in ('c57c1006', '440f1006', 'c53a10c0', '0fae0e', 'eb00'):
            with self.subTest(middle=middle):
                text = render(middle)
                self.assertIn('m.load_vec<4>(', text)
                self.assertNotIn('m.load_vec<4,', text)

    def test_bounded_details_and_repeatable_emission(self):
        # More than two full blocks. Verify eviction across repeated emission
        # and the same PCs with different memory operands.
        raw = '48 8b 47 08 48 03 47 10 48 89 47 18 ' * 64 + 'c3'
        rows = self.rows(raw)
        references = []
        disasm = arm_native.decoder.disasm

        def track(*args):
            for insn in disasm(*args):
                references.append(weakref.ref(insn))
                yield insn

        with patch.object(arm_native.decoder, 'disasm', track):
            plan = inventory(rows, len(rows))
            self.assertTrue(references)
            self.assertFalse(any(ref() for ref in references))
            output = list(emit(*plan, resume_all=True))
            self.assertLessEqual(sum(ref() is not None for ref in references), 64)
            other = inventory(self.rows(raw.replace('47 08', '47 20')), len(rows))
            for (blocks, _, _), displacement in ((plan, 8), (other, 32)):
                first, *_ = blocks[BASE][0]
                self.assertEqual(first.operands[1].mem.disp, displacement)
            self.assertEqual(output, list(emit(*plan, resume_all=True)))

    def test_conflicts_and_checked_interiors(self):
        def trained(offset, raw):
            return dict(pc=BASE+offset, hex=raw, retired=1)
        for rows in ([trained(0, '90c3'), trained(1, '90')],
                     [trained(0, '0f0b'), trained(1, '0b')],
                     [trained(0, 'b801000000ebfa')]):
            for order in (rows, rows[::-1]):
                with self.assertRaisesRegex(ValueError, 'conflicting|overlapping'):
                    inventory(order, len(order), allow_empty=True)

    def test_sparse_entry_and_direct_jump(self):
        image = bytes.fromhex('cc cc eb 02 cc cc 31 c0 c3')
        rows = discover(image, BASE, BASE+2)
        self.assertEqual(rows, [dict(pc=BASE+2, hex='eb02', sources=('entry',)),
                                dict(pc=BASE+6, hex='31c0c3', sources=('direct',))])
        blocks, spans, observed = inventory(rows, len(rows))
        self.assertEqual(set(blocks), observed)
        self.assertEqual(spans, [(BASE+2, image[2:4]), (BASE+6, image[6:])])

    def test_unreachable_calls_and_loops_are_data(self):
        for suffix in ('cc 83 e9 01 75 fb c3', 'e8 01 00 00 00 c3 31 c0 c3'):
            self.assertEqual(self.rows('c3 '+suffix), [dict(pc=BASE, hex='c3', sources=('entry',))])

    def test_speculative_targets_stay_out_of_inventory(self):
        loop = bytes.fromhex('c3 cc 83 e9 01 75 fb c3')
        call = bytes.fromhex('c3 e8 01 00 00 00 c3 31 c0 c3')
        self.assertEqual(audit(loop, BASE, BASE)['unverified_loops'], 1)
        self.assertEqual(audit(call, BASE, BASE)['unverified_calls'], 1)
        self.assertEqual(audit(call, BASE, BASE+1)['unique_candidates'], 0)
        self.assertTrue(audit(loop, BASE, BASE, limit=1)['incomplete'])
        self.assertEqual(audit(bytes.fromhex('c3 e8 00 10 00 00'), BASE, BASE)['unique_candidates'], 0)

    def test_direct_call_and_return_continuation(self):
        stats = {}
        rows = self.rows('e8 03 00 00 00 90 c3 cc 31 c0 c3', stats=stats)
        self.assertEqual({r['pc']-BASE: r['hex'] for r in rows},
                         {0: 'e803000000', 5: '90c3', 8: '31c0c3'})
        blocks, _, _ = inventory(rows, len(rows))
        self.assertEqual(blocks[BASE][0][2], [BASE+8, BASE+5])
        self.assertEqual((stats['decoded'], stats['direct'], stats['continuations']), (5, 1, 1))

    def test_padded_call(self):
        # Padded rel32 CALLs use the end of the entire instruction as
        # both the displacement base and the address pushed on the stack.
        for disp in (-24, 0, 8):
            raw = bytes.fromhex('666648e8') + disp.to_bytes(4, 'little', signed=True)
            i = next(arm_native.decoder.disasm(raw, BASE))
            body, edges, cc = arm_native.lower(i)
            self.assertEqual((edges, cc), ([BASE+8+disp, BASE+8], None))
            self.assertEqual(body, ['if (!m.write<8>(m.r[4] - 8, 0x1008ULL)) return;', 'm.r[4] -= 8;'])
        for raw in ('66e800000000', '666648e900000000', '666648ffd0', '666648e8f8efffff'):
            i = next(arm_native.decoder.disasm(bytes.fromhex(raw), BASE))
            with self.subTest(raw=raw), self.assertRaises(arm_native.Unsupported):
                arm_native.lower(i)

    def test_indirect_call_only_has_continuation(self):
        stats = {}
        rows = self.rows('ff 15 02 00 00 00 90 c3 10 10 00 00 00 00 00 00 c3', stats=stats)
        self.assertEqual([r['hex'] for r in rows], ['ff1502000000', '90c3'])
        self.assertEqual((stats['indirect'], stats['continuations']), (1, 1))
        for jump in ('ff e0', 'ff 25 00 00 00 00', '3e ff e0'):
            self.assertEqual([r['hex'] for r in self.rows(jump+' 90 c3')], [jump.replace(' ', '')])

    def test_backedge_and_duplicate_paths(self):
        code = '90 83 e9 01 75 fb c3'
        rows = self.rows(code)
        self.assertEqual([r['hex'] for r in rows], ['90', '83e90175fb', 'c3'])
        self.assertEqual(self.rows(code), rows)
        # LOOP is relative even though Capstone omits the generic jump group.
        for op in ('e2', '75'):
            rows = self.rows(op+' 00 90 c3')
            self.assertEqual([r['pc']-BASE for r in rows], [0, 2])

    def test_external_edges_are_boundaries(self):
        stats = {}
        self.assertEqual([r['hex'] for r in self.rows('75 fc c3', stats=stats)], ['75fc', 'c3'])
        self.assertEqual(stats['external'], 1)
        self.assertEqual([r['hex'] for r in self.rows('eb 01 c3')], ['eb01'])

    def test_stops_and_checked_gap(self):
        for stop in ('cc', '0f 0b', 'f4', 'cd 80', '0f 05', 'c2 08 00', 'f3 c3'):
            self.assertEqual([r['hex'] for r in self.rows(stop+' 90 c3')], [stop.replace(' ', '')])
        rows = self.rows('90 9f 31 c0 c3')  # LAHF remains checked.
        blocks, spans, _ = inventory(rows, len(rows))
        self.assertEqual(set(blocks), {BASE, BASE+2})
        self.assertEqual([(pc, data.hex()) for pc, data in spans], [(BASE, '90'), (BASE+2, '31c0c3')])

    def test_independent_metadata_and_provider_limits(self):
        # Repeated proposals still spend the row budget before deduplication.
        def batch(count):
            return chain(repeat((1, 'relative'), count - 1), [(2, 'init+symbol')])

        rows = self.rows('c3 c3 c3', seeds=batch(1_000_000),
                         providers=[lambda *_: batch(500_000)])
        self.assertEqual([r['sources'] for r in rows],
                         [('entry',), ('relative',), ('init+symbol',)])
        with self.assertRaisesRegex(ValueError, 'too many static seeds'):
            self.rows('c3 c3 c3', seeds=batch(1_000_001))
        with self.assertRaisesRegex(ValueError, 'too many static seeds'):
            self.rows('c3 c3 c3', providers=[lambda *_: batch(500_000),
                                             lambda *_: [(0, 'extra')]])

    def test_default_reaches_return_after_five_million_instructions(self):
        data = b'\x90' * 5_000_000 + b'\xc3'
        stats = {}
        rows = discover(data, BASE, BASE, stats=stats)
        self.assertEqual((stats['decoded'], stats['capped']), (len(data), 0))
        self.assertEqual((rows[-1]['pc'], rows[-1]['hex']), (BASE + len(data) - 1, 'c3'))

    def test_explicit_budget_is_optional_and_shared_across_paths(self):
        data = b'\xc3' * 3
        stats = {}
        inputs = dict(seeds=[(1, 'symbol')], providers=[lambda *_: [(2, 'callback')]])
        for limit, decoded, capped in [(2, 2, 1), (None, 3, 0), (5_000_001, 3, 0)]:
            discover(data, BASE, BASE, limit, stats=stats, **inputs)
            self.assertEqual((stats['decoded'], stats['capped']), (decoded, capped))
        self.assertEqual(audit(data, BASE, BASE, 5_000_001), audit(data, BASE, BASE))
        for limit in (False, True, -1):
            with self.assertRaisesRegex(ValueError, 'instruction budget'):
                discover(data, BASE, BASE, limit)

    def test_budget_includes_decode_failures(self):
        stats = {}
        self.assertEqual(self.rows('90 eb fd', limit=1, stats=stats)[0]['hex'], '90')
        self.assertEqual(stats['capped'], 1)
        self.assertEqual(len(self.rows('90 eb fd', limit=2, stats=stats)), 1)
        self.assertEqual(stats['capped'], 0)
        self.assertEqual(self.rows('0f', stats=stats), [])
        self.assertEqual((stats['invalid'], stats['decoded']), (1, 0))
        self.assertEqual([r['hex'] for r in self.rows('74 01 c3 0f', limit=2, stats=stats)], ['7401'])
        self.assertEqual((stats['invalid'], stats['capped']), (1, 1))
        self.assertEqual([r['hex'] for r in self.rows('90 e8 00 00')], ['90'])
        rows = self.rows('90 '*129 + 'c3')
        self.assertEqual([len(r['hex'])//2 for r in rows], [64, 64, 2])

    def test_owner_text_range(self):
        # Same boundaries as the runtime descriptor in cold_cache.cpp.
        cap = 256 << 20
        for size in (1, 64 << 20, (64 << 20) + 1, 144 << 20, cap):
            self.assertTrue(valid_text_range(LIMIT - size, size))
            self.assertFalse(valid_text_range(LIMIT - size + 1, size))
        for size in (0, cap + 1, (1 << 64) - 1):
            self.assertFalse(valid_text_range(BASE, size))

        with TemporaryDirectory() as folder:
            path = Path(folder) / 'rx'
            path.write_bytes(b'\xc3')
            text = StartupText(str(LIMIT - 1), path)
            self.assertEqual(discover(text.data, text.base, text.base)[0]['hex'], 'c3')
            lines = emit({}, [], set(), arm_runtime=True, image=(text.base, text.data))
            next(lines)
            self.assertEqual(next(lines), '#define PS5_ARM_IMAGE_RANGE 0x7fffffffffffULL, 1ULL')
            with self.assertRaises(ValueError):
                next(emit({}, [], set(), arm_runtime=True, image=(text.base, b'XX')))
            # File shortened or extended between stat and read.
            for data in (b'', b'XX'):
                with patch.object(Path, 'open', return_value=BytesIO(data)), self.assertRaises(ValueError):
                    StartupText(str(BASE), path)

    def test_invalid_ranges_and_overlaps(self):
        for data, base, entry, limit in (
                (b'', BASE, BASE, 1), (b'X', 0, 0, 1), (b'X', BASE, BASE-1, 1),
                (b'X', BASE, BASE+1, 1), (b'XX', LIMIT-1, LIMIT-1, 1),
                (b'X', BASE, BASE, 0), (b'X', BASE, BASE, 1.5)):
            with self.assertRaises(ValueError):
                discover(data, base, entry, limit)
        self.assertEqual(discover(b'\xc3', LIMIT-1, LIMIT-1)[0]['pc'], LIMIT-1)
        # A backward target inside MOV, then a MOV spanning a prior target.
        for image in ('b8 01 00 00 00 eb fa', '75 02 b8 01 c3 00 00 c3'):
            with self.assertRaisesRegex(ValueError, 'overlapping'):
                self.rows(image)


class LibraryInputs(unittest.TestCase):
    def setUp(self):
        folder = TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.row = dict(index=1, base=BASE + 16, entry=BASE + 17, sha256='a'*64)
        for index in (1, 2):
            for name in ('image', 'callbacks', 'tables', 'seeds'):
                self.write(f'{index}.{name}', b'abc')

    def write(self, name, data):
        path = self.root / name
        path.write_bytes(data)
        path.chmod(0o600)

    def parse(self, rows, version=1):
        self.write('manifest.json', json.dumps(dict(version=version, libraries=rows)).encode())
        return arm_prebuild.read_libraries(self.root, BASE, 16)

    def test_mapping_order_identity_and_all_sidecars(self):
        self.assertFalse(self.parse([]))
        lower = dict(self.row, index=2, base=BASE-4, entry=BASE-3)
        first, second = self.parse([self.row, lower])
        self.assertEqual([first.base, second.base], [BASE+16, BASE-4])
        original = first.identity()
        for name in ('image', 'callbacks', 'tables', 'seeds'):
            self.write('1.'+name, b'xyz')
            self.assertNotEqual(original, first.identity())
            self.write('1.'+name, b'abc')
        for field in (dict(entry=BASE+16), dict(sha256='b'*64), dict(base=BASE+17)):
            changed, = self.parse([dict(self.row, **field)])
            self.assertNotEqual(original, changed.identity())

    def test_single_image_emits_resume_data(self):
        for name in ('callbacks', 'tables'):
            self.write(name, b'')
        self.write('image', bytes.fromhex('90 eb 00 c3'))
        arm_prebuild.generate_images(self.root / 'program.hpp', self.root / 'image',
                                     BASE, BASE, False, (), {}, [])
        self.assertTrue((self.root / 'sites.bin').read_bytes())
        self.assertIn(f'_ps5_r{BASE}_sites:', (self.root / 'resume_data.s').read_text())

    def test_continuations_are_local_to_each_image(self):
        for name in ('callbacks', 'tables', '1.callbacks', '1.tables'):
            self.write(name, b'')
        self.write('1.seeds', b'elf no-unwind-header\n')
        self.write('image', bytes.fromhex('90 eb 00 c3'))
        self.write('1.image', bytes.fromhex('90 c3'))
        images = self.parse([dict(self.row, entry=self.row['base'])])
        parts, _, _ = arm_prebuild.generate_images(self.root / 'program.hpp', self.root / 'image',
                                             BASE, BASE, False, (), {}, images)
        for index, base in enumerate((BASE, images[0].base)):
            directory = self.root / str(index)
            self.assertIn(directory / 'resumes.hpp', parts)
            self.assertIn(f'void r{base}(Machine&);', (directory / 'shared.hpp').read_text())
            self.assertIn(f'r{base}ERNS1_7MachineE'.encode(), (self.root / 'entries.o').read_bytes())
            resumes = (directory / 'resumes.hpp').read_text()
            assembly = (directory / 'resume_data.s').read_text()
            self.assertIn(f'void r{base}(Machine& m)', resumes)
            for table in ('sites', 'values', 'pages', 'chunks'):
                self.assertTrue((directory / f'{table}.bin').is_file())
                symbol = f'ps5_r{base}_{table}'
                self.assertIn(symbol, resumes)
                self.assertIn(f'_{symbol}:', assembly)

    def test_checked_only_library_retains_identity(self):
        # UD2 has no native lowering. Only the main image must yield a graph.
        code = bytes.fromhex('0f 0b')
        for name in ('callbacks', 'tables', '1.callbacks', '1.tables'):
            self.write(name, b'')
        self.write('1.seeds', b'elf no-unwind-header\n')
        self.write('1.image', code)
        self.write('image', bytes.fromhex('eb 00 c3'))
        images = self.parse([dict(self.row, entry=self.row['base'])])
        header = self.root / 'program.hpp'
        arm_prebuild.generate_images(header, self.root / 'image', BASE, BASE, False, (), {}, images)
        self.assertIn('const Entry entries[2]', header.read_text())
        self.assertFalse((self.root / '1/resumes.hpp').exists())
        self.assertFalse((self.root / '1/resume_data.s').exists())
        self.assertEqual(list((self.root / '1').glob('*.bin')), [])
        self.assertFalse((self.root / '1/spans.inc').exists())
        self.assertIn(f"library_{images[0].base},", header.read_text())
        digest = ','.join(map(str, hashlib.sha256(code).digest()))
        self.assertIn(digest, (self.root / '1/program.hpp').read_text())
        with self.assertRaisesRegex(arm_prebuild.Failure, 'static_generation_failed'):
            arm_prebuild.generate_images(self.root / 'bad.hpp', self.root / '1.image',
                                         BASE, BASE, False, (), {}, [])

    def test_invalid_manifest(self):
        for changes in (dict(index=2), dict(index=True), dict(base=BASE+15),
                        dict(base=LIMIT-1, entry=LIMIT-1), dict(entry=BASE+19),
                        dict(entry=BASE+15), dict(sha256='not-a-digest'), dict(path='../')):
            with self.subTest(changes=changes), self.assertRaises(arm_prebuild.Failure):
                self.parse([dict(self.row, **changes)])
        with self.assertRaises(arm_prebuild.Failure):
            self.parse([self.row, dict(self.row, index=2)])
        with self.assertRaises(arm_prebuild.Failure):
            self.parse([], version=2)
        self.write('manifest.json', b'{"version":1,"libraries":[],"libraries":[]}')
        with self.assertRaises(arm_prebuild.Failure):
            arm_prebuild.read_libraries(self.root, BASE, 16)
        (self.root / '1.image').chmod(0o644)
        with self.assertRaisesRegex(arm_prebuild.Failure, 'unsafe_static_cache'):
            self.parse([self.row])


if __name__ == '__main__':
    unittest.main()
