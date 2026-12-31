"""Synthetic CLI checks for private N0 startup extension, without a guest or compiler."""
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native
import arm_prebuild
from arm_prebuild import ImageUnits
import native_graph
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
    def test_static_launch_inspection_failure(self):
        inspector = self.root / 'ps5run'
        inspector.write_text('#!/bin/sh\necho private-path >&2\necho "$REPORT"\nexit "$CODE"\n')
        inspector.chmod(0o700)
        command = [sys.executable, '-B', arm_prebuild.__file__, '--build-dir', self.root,
                   '--source', self.root / 'private-path', '--launch']
        report = dict(schema_version=1, track='inspect', status='fail', executed=False,
                      last_stage='none', reason='file_too_large')
        expected = dict(status='fail', executed=False, reason='static_inspect_failed')

        def launch(raw, code=1):
            env = dict(os.environ, REPORT=raw, CODE=str(code))
            env.pop('PS5_SELECTED_EXECUTABLE_SHA256', None)
            result = subprocess.run(command, env=env, capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertEqual(result.stdout, '')
            return json.loads(result.stderr)

        self.assertEqual(launch(json.dumps(report)), dict(expected, inspect_reason=report['reason']))
        self.assertEqual(launch(json.dumps(report), 2), expected)
        for raw in ['bad json', '[]', json.dumps(dict(report, reason='/private/path')),
                    json.dumps(dict(report, executed=0)), json.dumps(dict(report, track='check')),
                    json.dumps(dict(report, status='pass')), json.dumps(dict(report, schema_version=True))]:
            with self.subTest(raw=raw):
                self.assertEqual(launch(raw), expected)
        self.assertFalse((self.root / '.arm-static').exists())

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

    def cli(self, *args, error=False, units=None):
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
                arm_native.main(units=units)
            finally:
                os.umask(saved)
        self.assertEqual(out.stat().st_mode & 0o077, 0)
        return out.read_text()

    def check_declarations(self, root):
        # Read the emitted C++ independently of the generator's dependency sets.
        symbol = re.compile(r'\bb\d+\b')
        parts = sorted(root.rglob('image*.hpp'))
        self.assertTrue(parts)
        for part in parts:
            body = part.read_text()
            include = part.with_suffix('.inc')
            self.assertIn(f'#include "{include.name}"', body)
            shared = part.with_name('shared.hpp').read_text().splitlines()
            used = set(symbol.findall(body))
            scoped = include.read_text()
            self.assertCountEqual(symbol.findall(scoped), used)
            expected = [line for line in shared
                        if not (match := symbol.search(line)) or match[0] in used]
            self.assertEqual(scoped.splitlines(), expected)

    def test_graph_exit_frame_shortcuts_and_bridge(self):
        # The graph exits to a compact head. Its non-root budget fallback
        # and the bridge's tail run in different units from their targets.
        rows = [dict(pc=4096, hex='7502 eb02 eb00 ffe0', retired=1),
                dict(pc=4128, hex='5059 525b e801000000 c3 c3', retired=1),
                dict(pc=4144, hex='c3', retired=1), dict(pc=4160, hex='c3', retired=1)]
        graph = native_graph.Graph((0,), (native_graph.Block(4096, 1, 2, 'branch', (1,)),
                                         native_graph.Block(4098, 1, 2, 'direct', ())))
        bridge, _, _ = arm_native.inventory([dict(pc=4192, hex='eb9e', retired=1)], 1)
        # Force one-block stripes and a compact continuation to expose
        # dependencies independently of the cost-based head selection.
        for index, order in enumerate((rows, rows[::-1])):
            root = self.root / str(index)
            root.mkdir()
            blocks, spans, observed = arm_native.inventory(order, len(rows))
            with contextlib.ExitStack() as files:
                owner = files.enter_context((root / 'program.hpp').open('x'))
                units = ImageUnits(files)
                units.start(owner, blocks, [graph])
                units.width = 1
                units.compact = {4100, 4160}
                for line in arm_native.emit(blocks, spans, observed, graphs=[graph], units=units,
                                            arm_runtime=True, image=(4096, bytes(128)), resume_all=True,
                                            shortcuts={4137: {4160}, 4138: {4137}}, bridges=bridge.items()):
                    units.stream.write(line + '\n')
            self.check_declarations(root)
            body = (root / 'image0.hpp').read_text()
            self.assertIn('return b4100(m)', body.split('void b4096(Machine& m)')[0])
            self.assertIn('return b4098(m)', body)
            other = (root / 'image1.hpp').read_text()
            self.assertIn('++m.links->frames', other)
            self.assertIn('return b4160(m)', other)
            self.assertIn('return b4137(m)', other)
            alias = (root / 'image1.inc').read_text()
            self.assertLess(alias.index('void r4096(Machine&);'), alias.index('Block b4160 = r4096;'))
            self.assertIn('void b4192(Machine&);', (root / 'shared.hpp').read_text())
            self.assertIn('return b4096(m)', other)

        def generated(root):
            return {p.name: p.read_bytes() for p in root.iterdir()}
        self.assertEqual(generated(self.root / '0'), generated(self.root / '1'))

    def test_predicted_call_continuations(self):
        # Five CALLs to the same RET use the host hint instead of a ladder.
        rx = self.root / 'rx'
        rx.write_bytes(b''.join(b'\xe8' + (21 - 5*i).to_bytes(4, 'little') for i in range(5))
                       + b'\xc3\xc3')
        with contextlib.ExitStack() as files:
            self.cli('--static', rx, '--base', 4096, '--entry', 4096, units=ImageUnits(files))
        self.check_declarations(self.root)
        bodies = ''.join(p.read_text() for p in self.root.glob('image*.hpp'))
        self.assertEqual(bodies.count('m.predict('), 5)
        self.assertIn('m.recall(', bodies)

    def test_compact_alias_alone_needs_resume_prototype(self):
        # No local split block or explicit resume tail in this unit.
        blocks, spans, observed = arm_native.inventory([dict(pc=4096, hex='c3 c3', retired=1)], 1)
        bridge, _, _ = arm_native.inventory([dict(pc=4100, hex='ebfb', retired=1)], 1)
        with contextlib.ExitStack() as files:
            units = ImageUnits(files)
            owner = files.enter_context((self.root / 'program.hpp').open('x'))
            units.start(owner, blocks, [])
            for line in arm_native.emit(blocks, spans, observed, units=units, arm_runtime=True,
                                        image=(4096, bytes.fromhex('c3 c3 cc cc eb fb')), bridges=bridge.items()):
                units.stream.write(line + '\n')
        self.check_declarations(self.root)
        include = (self.root / 'image0.inc').read_text()
        self.assertNotIn('Block b4096', include)
        self.assertLess(include.index('void r4096(Machine&);'), include.index('Block b4097 = r4096;'))
        self.assertNotIn('r4096', (self.root / 'image0.hpp').read_text())

    def test_missing_block_is_not_an_implicit_external(self):
        with contextlib.ExitStack() as files:
            units = ImageUnits(files)
            owner = files.enter_context((self.root / 'program.hpp').open('x'))
            units.start(owner, {}, [])
            units.function()
            units.block(4096)
            with self.assertRaisesRegex(ValueError, 'undeclared block target'):
                units.declarations({}, (), 'r4096')

    def test_parallel_owner_matches_single_unit(self):
        rx = self.root / 'rx'
        rx.write_bytes(bytes.fromhex('85c0 7404 01d0 eb02 29d0 c3 90 c3'))
        args = ['--static', rx, '--base', 4096, '--entry', 4096, '--dispatch-stats']
        single = self.cli(*args)
        with contextlib.ExitStack() as files:
            units = ImageUnits(files)
            owner = self.cli(*args, units=units)
        self.check_declarations(self.root)
        shared = (self.root / 'shared.hpp').read_text()
        self.assertEqual(entries(owner), entries(single))
        self.assertEqual(spans(owner), spans(single))
        self.assertIn('PS5_ARM_DISPATCH_PLAN', shared)
        self.assertIn('inline constexpr std::array', shared)
        self.assertNotIn('Machine& m)', owner + shared)
        resumes, *parts = [Path(part.name).read_text() for part in units.parts]
        self.assertEqual(owner.count(', r4096}'), single.count(', r'))
        self.assertEqual(resumes.count('PS5_ARM_BLOCK void r4096(Machine& m)'), 1)
        self.assertGreater(len(parts), 1)
        for part in parts:
            self.assertIn('Machine& m)', part)
            self.assertNotIn('Entry entries', part)
            self.assertNotIn('template<bool Resume>', part)
        def definitions(text):
            return re.findall(r'PS5_ARM_BLOCK void ((?:b|ordinary|graph)\d+)\(Machine& m\)', text)
        self.assertCountEqual(definitions(single), [fn for part in parts for fn in definitions(part)])

    def test_one_continuation_walk_per_static_image(self):
        # Two calls share a callee. Its nested call enters a loop with a RET exit.
        main = self.root / 'main'
        main.write_bytes(bytes.fromhex('e806000000 e801000000 c3 e801000000 c3 75fe c3'))
        seeds = self.root / 'seeds'
        seeds.write_text('elf none\n')

        def chain(depth):
            return bytes.fromhex('e801000000 c3 ' + 'eb00 ' * (depth-1) + 'c3')

        def generate(name):
            root = self.root / name
            root.mkdir()
            callbacks, tables = root / 'callbacks', root / 'tables'
            callbacks.touch()
            tables.touch()
            libraries = []
            for base, code in ((8192, chain(64)), (12288, chain(65)), (16384, b'\xc3'), (20480, b'\x0f\x0b')):
                rx = root / f'{base}.rx'
                rx.write_bytes(code)
                libraries.append(arm_prebuild.Library(base, base, 'a'*64, rx, callbacks, tables, seeds))
            report = io.StringIO()
            with contextlib.redirect_stderr(report):
                arm_prebuild.generate_images(root / 'program.hpp', main, 4096, 4096, False, (), {}, libraries)
            self.check_declarations(root)
            files = {p.relative_to(root): p.read_bytes() for p in root.rglob('*') if p.is_file()}
            return files, report.getvalue()

        # Recreate the previous independent walk via the direct emitter API.
        emit = arm_native.emit

        def rebuild(*args, **kwargs):
            kwargs.pop('shortcuts', None)
            return emit(*args, **kwargs)

        with patch.object(arm_native, 'emit', wraps=rebuild) as original:
            reference = generate('reference')
        with patch.object(arm_native, 'continuations', wraps=arm_native.continuations) as builds, \
                patch.object(native_graph, 'select_static', wraps=native_graph.select_static) as selected, \
                patch.object(arm_native, 'emit', wraps=emit) as emitted:
            result = generate('shared')
        self.assertEqual(result, reference)
        expected = [{0x1010: {0x1005, 0x100a}, 0x1013: {0x1010}}, {0x2084: {0x2005}}, {}, {}, {}]
        self.assertEqual(builds.call_count, len(expected))
        for build, plan, before, after, targets in zip(
                builds.call_args_list, selected.call_args_list, original.call_args_list,
                emitted.call_args_list, expected, strict=True):
            self.assertIs(build.args[0], plan.args[0])
            self.assertIs(plan.args[2], after.kwargs['shortcuts'])
            self.assertEqual(plan.args[2], targets)
            self.assertEqual(before.args[4], after.args[4])  # Graph roots, nodes and ordered edges.

    def test_supplied_continuations_still_require_validated_spans(self):
        inventory = arm_native.inventory([dict(pc=4096, hex='c3', retired=1)], 1)
        with self.assertRaisesRegex(ValueError, 'unvalidated return continuation'):
            list(arm_native.emit(*inventory, shortcuts={4096: {4097}}))

    def test_trace_continuations_use_final_inventory(self):
        # Startup supplies both the callee and the continuation of the ranked CALL.
        self.evidence([(4096, 1, 'e801000000'), (4101, 1, 'c3'), (4102, 1, 'c3')])
        trace = self.root / 'trace'
        trace.write_bytes(b''.join(pc.to_bytes(8, 'little') for pc in [4096, 4102, 4101, 0]*3))
        for flag in ('--graph-trace', '--region-trace'):
            with self.subTest(flag=flag), patch.object(arm_native, 'continuations',
                                                      wraps=arm_native.continuations) as builds:
                header = self.cli(*self.extended, flag, trace)
                builds.assert_called_once()
                self.assertIn('target == 0x1005ULL', header)
                self.assertIn('!m.memory.text(target)', header)

    def test_static_owner_from_bytes_only(self):
        # Conditional branch, fallthrough, join and return. Skip trailing data.
        rx = self.root / 'rx'
        rx.write_bytes(bytes.fromhex('85c0 7404 01d0 eb02 29d0 c3 90 c3'))
        args = ['--static', rx, '--base', 4096, '--entry', 4096]
        header = self.cli(*args)
        self.assertEqual(header, self.cli(*args))
        # Resume only at exact instruction boundaries, including both
        # interior branches, without adding the unreachable bytes.
        self.assertEqual(entries(header), {4096, 4098, 4100, 4102, 4104, 4106})
        self.assertIn('{0x1002ULL, r4096}', header)
        self.assertIn('{0x1006ULL, r4100}', header)
        self.assertEqual(spans(header), {4096: rx.read_bytes()[:11]})
        self.assertIn('#define PS5_ARM_OWNER_GRAPHS 2', header)
        self.assertIn('void graph4096(', header)
        self.assertIn('#define PS5_ARM_IMAGE_SHA256 {' +
                      ','.join(map(str, hashlib.sha256(rx.read_bytes()).digest())) + '}', header)
        self.assertNotIn('PS5_ARM_WARM_SITES', header)
        self.assertIn('PS5_ARM_DISPATCH_PLAN', self.cli(*args, '--dispatch-stats'))
        self.cli(*args[:-2], error=True)
        for extra in (self.warm, self.profile, ['--graph-trace', rx], ['--region-trace', rx],
                      ['--fallback-log', rx], ['--blocks', 1], ['--page-bridges']):
            self.cli(*args, *extra, error=True)
        rx.write_bytes(bytes.fromhex('90 c3'))
        self.cli(*args, error=True)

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

    def test_warm_fallback_only_uses_final_dispatch_table(self):
        self.evidence([(4096, 3, '9090c3'), (8192, 1, '0f0b'), (4097, 1, '90'),
                       (12288, 1, '90'), (4098, 1, 'c3'), (5120, 1, '0f0b')])
        flag = '--warm-fallback-only'
        self.cli(*self.profile, flag, error=True)
        # Inside a compiled span does not imply a public resume entry.
        ordinary = self.cli(*self.profile, *self.warm)
        self.assertEqual(entries(ordinary), {4096})
        self.assertEqual(self.cli(*self.profile, *self.warm, flag), ordinary)
        # The startup shapes add a primary entry and two interior resumes.
        original = self.cli(*self.extended)
        self.assertEqual(entries(original), {4096, 4097, 4098, 12288})
        self.assertIn('{0x1001ULL, r4096}', original)
        self.assertIn('{0x1002ULL, r4096}', original)
        self.assertIn('{0x3000ULL, b12288}', original)
        self.assertEqual(original.split('// Generated')[0].splitlines()[2:-1],
                         ['  0x2000ULL,', '  0x1001ULL,', '  0x3000ULL,', '  0x1002ULL,', '  0x1400ULL,'])
        reduced = self.cli(*self.extended, flag)
        self.assertEqual(reduced, '#define PS5_ARM_WARM_SITES 1\n'
                                 'static constexpr uint64_t warm_sites[] = {\n'
                                 '  0x2000ULL,\n  0x1400ULL,\n};\n' + original[original.index('// Generated'):])

    def test_warm_fallback_only_empty(self):
        self.evidence([(4096, 1, '90'), (8192, 1, '90')])
        original = self.cli(*self.extended)
        self.assertIn('PS5_ARM_WARM_SITES', original)
        self.assertEqual(self.cli(*self.extended, '--warm-fallback-only'),
                         original[original.index('// Generated'):])
        self.path.write_text(self.path.read_text().replace('4096', '4097'))
        self.cli(*self.extended, '--warm-fallback-only', error=True)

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
        # still be an independent entry. The LOCK ADD is native. The
        # load can fault after one completed NOP.
        self.evidence([(4096, 1, '90'), (8192, 3, '900f0b90'),
                       (12288, 1, 'f00107'), (16384, 2, '90488b07')])
        code = self.cli(*self.extended)
        self.assertEqual(spans(code), {4096: b'\x90', 8192: b'\x90', 8195: b'\x90',
                                       12288: bytes.fromhex('f00107'), 16384: bytes.fromhex('90488b07')})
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

    def test_static_fallthrough(self):
        # The ordinary count check still rejects the miscounted record.
        # Re-decode separately from the matched text, including a faulting
        # load. Stop before the extra executable NOP in the image.
        raw = self.root / 'text'
        extension = [*self.extended, '--startup-text', '0x1000', raw]
        code = '486307488d5004'
        self.evidence([(4096, 1, '7510'), (4098, 3, code), (8192, 1, 'c3')])
        before = self.cli(*self.extended)
        self.assertEqual(entries(before), {4096, 8192})
        raw.write_bytes(bytes.fromhex('7510' + code + '90'))
        after = self.cli(*extension)
        self.assertEqual(entries(after), entries(before) | {4098, 4101})
        self.assertEqual(spans(after), {**spans(before), 4098: bytes.fromhex(code)})
        self.assertIn('m.refuse(0x1002ULL, budget - 0)', after)
        self.assertIn('m.commit(0x1009ULL, budget - 2)', after)
        self.assertEqual(self.cli(*extension), after)
        self.assertEqual(self.cli(*self.extended), before)

    def test_static_call_return(self):
        # CALL targets the existing RET. Only the separately re-decoded
        # return span may be added, never the trailing NOP in the image.
        raw = self.root / 'text'
        call, tail = 'e8fb0f0000', '488b0790'
        raw.write_bytes(bytes.fromhex(call + tail + '90'))
        self.evidence([(4096, 1, call), (4101, 3, tail), (8192, 1, 'c3')])
        before = self.cli(*self.extended)
        self.assertEqual(entries(before), {4096, 8192})
        after = self.cli(*self.extended, '--startup-text', '4096', raw)
        self.assertEqual(entries(after), entries(before) | {4101, 4104})
        self.assertEqual(spans(after), {**spans(before), 4101: bytes.fromhex(tail)})
        self.assertIn('m.commit(0x2000ULL, budget - 1)', after)
        self.assertIn('m.refuse(0x1005ULL, budget - 0)', after)
        self.assertIn('m.commit(0x1009ULL, budget - 2)', after)
        self.assertEqual(self.cli(*self.extended), before)

    def test_static_call_requires_return_edge(self):
        # Corrupt just the lowered edge list while keeping all byte and
        # boundary proofs valid. A guessed return PC must never suffice.
        raw = self.root / 'text'
        raw.write_bytes(bytes.fromhex('e8fb0f000090'))
        rows = self.evidence([(4096, 1, 'e8fb0f0000'), (4101, 2, '90')])
        text = native_warm.StartupText('4096', raw)
        native_warm.hints(self.path, rows, startup=[], text=text)
        blocks, _, _ = arm_native.inventory(rows, 1)
        insn, body, edges, cc = blocks[4096][-1]
        self.assertEqual(edges, [8192, 4101])
        self.assertEqual(text.fallthroughs(blocks, arm_native.lower),
                         [dict(pc=4101, hex='90', insns=1, retired=0)])
        for invalid in ([], [4101], [8192, 4102], [8192, 4101, 4102]):
            with self.subTest(edges=invalid):
                blocks[4096][-1] = (insn, body, invalid, cc)
                self.assertEqual(text.fallthroughs(blocks, arm_native.lower), [])

    def test_static_call_rejections(self):
        raw = self.root / 'text'
        extension = [*self.extended, '--startup-text', '4096', raw]
        call = 'e8fb0f0000'
        for head, count, tail in [('ffd0', 1, '90'), ('ff10', 1, '90'),
                                  (call, 2, '90'), (call, 1, '9048'),
                                  (call, 1, '900f0b'), (call, 1, '90c3')]:
            with self.subTest(head=head, count=count, tail=tail):
                raw.write_bytes(bytes.fromhex(head + tail))
                self.evidence([(4096, count, head), (4096 + len(head)//2, 3, tail)])
                self.cli(*extension, error=True)

        self.evidence([(4096, 1, call), (4101, 3, '9090')])
        for data in ('e8fa0f00009090', call + '9091', call + '90'):
            with self.subTest(data=data):
                raw.write_bytes(bytes.fromhex(data))
                self.cli(*extension, error=True)

        raw.write_bytes(bytes.fromhex(call + '909090'))
        for occupied in (4101, 4102, 4103):
            with self.subTest(occupied=occupied):
                self.evidence([(4096, 1, call), (4101, 3, '9090'), (occupied, 1, '90')])
                self.cli(*extension, error=True)

    def test_static_call_bridge(self):
        # The unreported load ends exactly at a separately published RET.
        # Keep both the cold resume and its precise refusal boundary.
        raw = self.root / 'text'
        call, gap = 'e8fb0f0000', '488b07'
        raw.write_bytes(bytes.fromhex(call + '90' + gap + 'c3'))
        self.evidence([(4096, 1, call), (4101, 2, '90'), (4105, 1, 'c3')])
        before = self.cli(*self.extended)
        self.assertEqual(entries(before), {4096, 4105})
        after = self.cli(*self.extended, '--startup-text', '4096', raw)
        self.assertEqual(entries(after), entries(before) | {4101, 4102})
        self.assertEqual(spans(after), {**spans(before), 4101: bytes.fromhex('90' + gap)})
        self.assertIn('m.refuse(0x1006ULL, budget - 1)', after)
        self.assertIn('m.commit(0x1009ULL, budget - 2)', after)
        self.assertEqual(self.cli(*self.extended), before)
        trace = self.root / 'trace'
        trace.write_bytes((4096).to_bytes(8, 'little'))
        args = [*self.extended, '--startup-text', 4096, raw, '--graph-trace', trace]
        self.cli(*args, '--no-arm-runtime', error=True)
        self.assertNotIn('PS5_ARM_OWNER_GRAPHS', self.cli(*args, '--graph-stack-ranges'))

    def test_static_call_bridge_instruction_limit(self):
        raw = self.root / 'text'
        call = 'e8fb0f0000'
        for n in (15, 16):
            with self.subTest(published=n):
                tail = '90' * n
                raw.write_bytes(bytes.fromhex(call + tail + '90c3'))
                self.evidence([(4096, 1, call), (4101, n+1, tail), (4102+n, 1, 'c3')])
                after = self.cli(*self.extended, '--startup-text', '4096', raw)
                self.assertEqual(entries(after), {4096, 4102+n} | set(range(4101, 4117)))
                self.assertEqual(spans(after)[4101], b'\x90' * 16)

    def test_combined_runtime(self):
        # Four linked blocks and a PLT exit, with no cross-page gaps.
        raw, trace = self.root / 'text', self.root / 'trace'
        data = bytes.fromhex('eb00 eb00 eb00 ff2500000000')
        raw.write_bytes(data)
        self.evidence([(4096, 4, data.hex())])
        trace.write_bytes(b''.join(pc.to_bytes(8, 'little') for pc in [4096,4098,4100,4102,0]*4))
        args = [*self.extended, '--startup-text', 4096, raw, '--graph-trace', trace]
        self.cli(*self.extended, '--arm-runtime', error=True)
        self.cli(*args, '--graph-stack-ranges', '--arm-runtime', error=True)
        header = self.cli(*args)
        self.assertTrue(header.startswith('#define PS5_ARM_OWNER_GRAPHS 2\n'))
        self.assertEqual(header, self.cli(*args, '--arm-runtime'))
        self.assertIn('#define PS5_ARM_OWNER_GRAPHS 2', header)
        self.assertIn('#define PS5_ARM_PROGRAM_ABI 1', header)
        self.assertIn('#define PS5_ARM_GENERATOR_VERSION 1', header)
        expected = ','.join(map(str, hashlib.sha256(data).digest()))
        self.assertIn(f'#define PS5_ARM_IMAGE_SHA256 {{{expected}}}', header)
        self.assertIn('#define PS5_ARM_DATA_OFFSETS 1', header)
        self.assertNotIn('#define PS5_ARM_PAGE_BRIDGES', header)
        self.assertNotIn('control_graph', header)
        self.assertEqual(header.count('void graph4096(Machine& m)'), 1)
        for pc in (4096, 4098, 4100, 4102):
            self.assertIn(f'void b{pc}(Machine& m) {{ if (!m.owned) {{ [[clang::musttail]] '
                          f'return ordinary{pc}(m); }} [[clang::musttail]] return graph4096(m); }}', header)
        self.assertIn('if (m.owned) m.try_service(', header)
        ordinary = self.cli(*self.extended, '--graph-trace', trace, '--graph-offsets')
        self.assertEqual(entries(header), entries(ordinary))
        self.assertEqual(spans(header), spans(ordinary))
        self.assertNotIn('control_graph', ordinary)
        self.assertNotIn('m.try_service(', ordinary)

    def test_checked_fallback_roots(self):
        raw, trace, log = (self.root / n for n in ('text', 'trace', 'log'))
        published = bytes.fromhex('eb00 eb00 eb00 ff2500000000')
        # A checked miss at an ADD reaches both sides of JNZ. Stop at
        # RET and UD2, leaving the valid but unreachable tail alone.
        gap = bytes.fromhex('01d0 7501 c3 0f0b 01d0')
        raw.write_bytes(published + gap)
        self.evidence([(4096, 4, published.hex())])
        trace.write_bytes(b''.join(pc.to_bytes(8, 'little') for pc in [4096,4098,4100,4102,0]*4))
        args = [*self.extended, '--startup-text', 4096, raw, '--graph-trace', trace]
        first = entries(self.cli(*args))
        log.write_text('ARM_RESIDUAL 9 4108 5 40 0\nARM_CALLSITE 9 4108 5 1 40 0\n'
                       'ARM_RESIDUAL 9 4115 1 0 0\nARM_RESIDUAL 9 9999 10 11 0\n')
        extended = self.cli(*args, '--fallback-log', log)
        self.assertEqual(entries(extended) - first, {4108, 4110, 4112})
        self.assertEqual(spans(extended)[4108], gap[:5])
        self.cli(*self.extended, '--fallback-log', log, error=True)
        for bad in ['9999 1 40 0', '4108 1 10 1', '4108 -1 4 0', '4108 3 4', '4108 0 2 0']:
            log.write_text('ARM_RESIDUAL 1 ' + bad + '\n')
            self.cli(*args, '--fallback-log', log, error=True)

    def test_fallback_never_reinterprets_published_bytes(self):
        raw, log = self.root / 'text', self.root / 'log'
        # MOV immediate contains bytes that would be a valid alternate
        # instruction stream. A supplemental bridge reserves the final RET.
        raw.write_bytes(bytes.fromhex('b8 01 d0 01 d0 c3'))
        text = native_warm.StartupText('4096', raw)
        text.publications.append((4096, 4101))
        log.write_text('ARM_RESIDUAL 1 4097 10 10 0\nARM_RESIDUAL 1 4101 1 1 0\n')
        rows, resumes = native_warm.fallback_paths(log, text, {}, [(4101, bytes([0xc3]))],
                                                   arm_native.lower)
        self.assertFalse(rows or resumes)
        with self.assertRaisesRegex(ValueError, 'does not match'):
            native_warm.fallback_paths(log, text, {}, [(4101, bytes([0xcc]))], arm_native.lower)

    def test_combined_image_ownership(self):
        raw, trace = self.root / 'text', self.root / 'trace'
        raw.write_bytes(bytes.fromhex('90c3'))
        trace.write_bytes(b''.join(pc.to_bytes(8, 'little') for pc in (128, 4096, 8192)))
        args = [*self.extended, '--startup-text', 4096, raw, '--graph-trace', trace]
        # Reduced and startup-only foreign rows cannot create code or hints.
        # The sole image row can also come exclusively from startup.
        sites = [(128, 1, 'c3'), (4096, 2, '90c3'), (8192, 1, '90')]
        for reduced in ((0,), (0, 1)):
            self.evidence(sites, reduced)
            header = self.cli(*args, '--warm-fallback-only')
            self.assertEqual(entries(header), {4096})
            self.assertEqual(spans(header), {4096: raw.read_bytes()})
            self.assertNotIn('PS5_ARM_WARM_SITES', header)
        # No replacement from below the ranked cut. An intersecting
        # publication must match in full, even below that cut.
        self.cli(*args, '--blocks', 1, error=True)
        for pc, data in ((4095, '9090'), (4097, 'c390'), (4096, '91')):
            self.evidence([*sites, (pc, 1, data)], (0, 1, 3))
            self.cli(*args, '--blocks', 2, error=True)

    def test_page_bridge_isolated_from_ordinary_entries(self):
        raw = self.root / 'text'
        # The profile contains two fully decoded prefixes. Each declared
        # count also includes the instruction missing across a page edge.
        data = bytearray(4100)
        data[:6] = bytes.fromhex('90c5fa2cc1c3')  # VCVTTSS2SI
        data[4096:] = bytes.fromhex('90ffc8c3')  # DEC
        raw.write_bytes(data)
        self.evidence([(8190, 2, '90'), (8193, 1, 'c3'),
                       (4094, 2, '90'), (4099, 1, 'c3')], reduced=(0, 2))
        before = self.cli(*self.extended)
        after = self.cli(*self.extended, '--startup-text', 4094, raw, '--page-bridges')
        self.assertEqual(entries(before), entries(after))
        self.assertEqual(spans(before), spans(after))
        self.assertNotIn('PS5_ARM_PAGE_BRIDGES', before)
        self.assertNotIn('return b4095(m)', after)
        self.assertNotIn('return b8191(m)', after)
        self.assertIn('bridge_entries[] = {\n  {0xfffULL, b4095},\n  {0x1fffULL, b8191},\n};', after)
        self.assertIn('bridge_4095[] = {197,250,44,193};', after)
        self.assertIn('bridge_8191[] = {255,200};', after)
        self.assertIn('m.enter(0xfffULL, 4, 1)', after)
        self.assertIn('if (!fp::truncate(', after)
        self.assertIn('m.refuse(0xfffULL, budget - 0)', after)
        self.assertIn('m.commit(0x1003ULL, budget - 1)', after)
        self.assertIn('return b4099(m)', after)

    def test_page_bridge_rejections(self):
        raw = self.root / 'text'
        self.cli(*self.extended, '--page-bridges', error=True)
        for base, head, n, gap, tail, extra in [
                (4092, '90', 2, 'ffc8', 1, []),  # No page crossing.
                (4093, '90', 2, 'ffc8', 1, []),  # Ends exactly at the edge.
                (4094, '90', 1, 'ffc8', 1, []),  # No missing instruction.
                (4094, '90', 3, 'ffc8', 1, []),  # Two missing.
                (4094, '90', 2, 'ffc8', 2, []),  # Inconsistent successor.
                (4093, 'eb00', 2, 'ffc8', 1, []),  # No direct fallthrough.
                (4094, '90', 2, 'ffc8', 1, [(4095, 0, '')]),
                (4094, '90', 2, 'ffc8', 1, [(4096, 0, '')]),
                (4094, '90', 2, 'ffc8', 1, [(4095, 1, 'ff')]),
                (4094, '90', 2, 'ffc890', 1, []),
                (4094, '90', 2, '7500', 1, []),
                (4094, '90', 2, '0f0b', 1, [])]:
            with self.subTest(base=base, head=head, n=n, gap=gap, tail=tail, extra=extra):
                raw.write_bytes(bytes.fromhex(head + gap + 'c3'))
                self.evidence([(base, n, head), (base + len(head + gap)//2, tail, 'c3'),
                               *extra], reduced=(0, 1))
                self.cli(*self.extended, '--startup-text', base, raw, '--page-bridges', error=True)

    def test_page_bridge_includes_an_isolated_prefix(self):
        raw = self.root / 'text'
        args = [*self.extended, '--startup-text', 4031, raw, '--page-bridges']
        # A fully published NOP leads to 63 other NOPs and a missing DEC.
        # Only the first NOP and final RET belong to the original tables.
        raw.write_bytes(bytes.fromhex('90' * 64 + 'ffc8c3'))
        sites = [(4031, 1, '90'), (4032, 64, '90' * 63), (4097, 1, 'c3')]
        self.evidence(sites)
        header = self.cli(*args)
        self.assertEqual(entries(header), {4031, 4097})
        self.assertEqual(spans(header), {4031: b'\x90', 4097: b'\xc3'})
        self.assertIn('bridge_4032[] = {' + '144,' * 63 + '255,200};', header)
        self.assertIn('m.enter(0xfc0ULL, 65, 64)', header)
        self.assertIn('m.commit(0x1001ULL, budget - 64)', header)
        # Even an empty conflicting publication invalidates the prefix.
        for additional in [(4032, 0, ''), (4050, 0, ''), (4050, 1, '90')]:
            self.evidence(sites + [additional])
            self.cli(*args, error=True)
        for prefix in ['90' * 64, '7400', 'eb00', '0f0b', '9048']:
            start = 4095 - len(prefix)//2
            raw.write_bytes(bytes.fromhex('90' + prefix + 'ffc8c3'))
            self.evidence([(start-1, 1, '90'), (start, 65 if len(prefix) == 128 else 2, prefix),
                           (4097, 1, 'c3')])
            self.cli(*self.extended, '--startup-text', start-1, raw, '--page-bridges', error=True)

    def test_page_bridge_total_instructions_bounded(self):
        raw = self.root / 'text'
        data, sites = bytearray(18 * 4096), []
        for page in range(1, 18):
            pc = (page + 1) * 4096 - 65
            offset = pc - 4096
            data[offset:offset+67] = bytes.fromhex('90' * 64 + 'ffc8c3')
            sites.extend([(pc, 1, '90'), (pc + 1, 64, '90' * 63), (pc + 66, 1, 'c3')])
        raw.write_bytes(data)
        args = [*self.extended, '--startup-text', 4096, raw, '--page-bridges']
        self.evidence(sites[:-3])
        self.assertEqual(self.cli(*args).count(', bridge_'), 16)
        self.evidence(sites)
        self.cli(*args, error=True)

    def test_page_bridge_direct_call_after_isolated_prefix(self):
        raw = self.root / 'text'
        args = [*self.extended, '--startup-text', 4093, raw, '--page-bridges']
        # The isolated NOP prefix ends in a CALL across two text pages.
        # The return and callee each have their own published RET.
        raw.write_bytes(bytes.fromhex('9090e801000000c3c3'))
        prefix = [(4093, 1, '90'), (4094, 2, '90')]
        targets = [(4100, 1, 'c3'), (4101, 1, 'c3')]
        self.evidence(prefix + targets)
        header = self.cli(*args)
        self.assertEqual(entries(header), {4093, 4100, 4101})
        self.assertIn('bridge_4094[] = {144,232,1,0,0,0};', header)
        self.assertIn('m.enter(0xffeULL, 6, 2)', header)
        self.assertRegex(header, r'm\.write<8>\([^\n]+, 0x1004ULL\)\) return m\.refuse\(0xfffULL, budget - 1\)')
        self.assertIn('m.commit(0x1005ULL, budget - 2)', header)
        self.assertIn('return b4101(m)', header)
        # A missing, incomplete or overlapping publication invalidates the
        # entire entry. A standalone gap cannot introduce a CALL either.
        for sites in [prefix + targets[:1], prefix + targets[1:],
                      prefix + [targets[0], (4101, 2, 'c3')],
                      prefix + targets + [(4096, 0, '')],
                      [(4093, 3, '9090')] + targets]:
            self.evidence(sites)
            self.cli(*args, error=True)
        raw.write_bytes(bytes.fromhex('9090ffd0c3'))
        self.evidence(prefix + [(4097, 1, 'c3')])
        self.cli(*args, error=True)

    def test_static_call_bridge_rejections(self):
        raw = self.root / 'text'
        call = 'e8fb0f0000'
        # Retain the original independently verified span when an extension
        # would cross an instruction boundary or introduce control flow.
        for head, gap in [(call, 'eb00'), (call, '7400'), (call, 'e800000000'),
                          (call, 'ffe0'), (call, 'c3'), (call, '0f0b'), (call, '488b'),
                          (call, '9090'), ('7510', '90')]:
            with self.subTest(head=head, gap=gap):
                start = 4096 + len(head)//2
                end = start + 1 + len(gap)//2
                raw.write_bytes(bytes.fromhex(head + '90' + gap + 'c3'))
                self.evidence([(4096, 1, head), (start, 2, '90'), (end, 1, 'c3')])
                after = self.cli(*self.extended, '--startup-text', '4096', raw)
                self.assertEqual(entries(after), {4096, start, end})
                self.assertEqual(spans(after)[start], b'\x90')

        # The image stops inside a MOV. A publication beyond the segment
        # cannot complete that instruction or authorize a resume there.
        raw.write_bytes(bytes.fromhex(call + '90488b'))
        self.evidence([(4096, 1, call), (4101, 2, '90'), (4105, 1, 'c3')])
        after = self.cli(*self.extended, '--startup-text', '4096', raw)
        self.assertEqual(entries(after), {4096, 4101, 4105})
        self.assertEqual(spans(after)[4101], b'\x90')

    def test_static_call_bridge_evidence(self):
        raw = self.root / 'text'
        call = 'e8fb0f0000'
        seed = [(4096, 1, call), (4101, 2, '90')]
        # A fully decoded endpoint must also be an existing compiled block.
        # Even a selected gameplay row needs its own count-matched proof.
        for endpoint, extra, reduced in [
                ('c3', [], (0,)),
                ('0f0b', [(4103, 1, '0f0b')], (0,)),
                ('c3', [(4103, 2, 'c3')], (0, 2)),
                ('c3', [(4103, 1, 'c3'), (4102, 0, '')], (0,)),
                ('c3', [(4103, 1, 'c3'), (4102, 2, '90')], (0,)),
                # No publication starts in the gap, but a truncated longer
                # publication already decoded the intervening instruction.
                ('4889c8', [(4103, 1, '4889c8'), (4101, 3, '909048')], (0,))]:
            with self.subTest(extra=extra):
                raw.write_bytes(bytes.fromhex(call + '9090' + endpoint))
                self.evidence(seed + extra, reduced=reduced)
                before = self.cli(*self.extended)
                after = self.cli(*self.extended, '--startup-text', '4096', raw)
                self.assertEqual(entries(after), entries(before) | {4101})
                self.assertEqual(spans(after)[4101], b'\x90')

        raw.write_bytes(bytes.fromhex(call + '90488b07c3'))
        self.evidence(seed + [(4105, 1, 'c3'), (4104, 0, '')])
        after = self.cli(*self.extended, '--startup-text', '4096', raw)
        self.assertEqual(entries(after), {4096, 4101, 4105})
        self.assertEqual(spans(after)[4101], b'\x90')

    def test_static_evidence(self):
        raw = self.root / 'text'
        extension = [*self.extended, '--startup-text', '4096', raw]
        self.evidence([(4096, 1, '7510'), (4098, 2, '90'), (4100, 1, 'c3')])
        for data in ('', '7510', '74109090c3', '75109190c3', '7510909090'):
            raw.write_bytes(bytes.fromhex(data))
            self.cli(*extension, error=True)
        raw.write_bytes(bytes.fromhex('75109090c3'))
        self.cli(*self.profile, '--startup-text', '4096', raw, error=True)
        self.cli(*self.extended, '--startup-text', '0', raw, error=True)
        self.cli(*self.extended, '--startup-text', (1 << 47) - 1, raw, error=True)
        self.cli(*self.extended, '--startup-text', '4096', self.root, error=True)
        self.assertEqual(entries(self.cli(*extension)), {4096, 4098, 4100})

    def test_static_never_replaces_reduced_rows(self):
        # Reduced rows and the ranked cut remain authoritative even when a
        # row reports an inconsistent count. Do not turn it into a new site.
        raw = self.root / 'text'
        raw.write_bytes(bytes.fromhex('751090'))
        self.evidence([(4096, 1, '7510'), (4098, 2, '90')], reduced=(0, 1))
        for blocks in (1, 2):
            self.cli(*self.extended, '--blocks', blocks, '--startup-text', 4096, raw, error=True)

        self.evidence([(4096, 2, '7510'), (4098, 2, '90')])
        self.cli(*self.extended, '--startup-text', 4096, raw, error=True)

    def test_static_rejections(self):
        raw = self.root / 'text'
        extension = [*self.extended, '--startup-text', '4096', raw]
        for head, n, code in [('eb10', 2, '90'), ('7510', 2, '9048'),
                              ('7510', 2, 'cc'), ('7510', 0, '90'),
                              ('7510', 3, '900f0b'), ('7510', 2, 'eb00'),
                              ('7510', 3, '90c3'), ('7510', 18, '90'*17)]:
            with self.subTest(head=head, code=code):
                raw.write_bytes(bytes.fromhex(head + code))
                self.evidence([(4096, 1, head), (4098, n, code)])
                self.cli(*extension, error=True)
        raw.write_bytes(bytes.fromhex('75109090'))
        self.evidence([(4096, 1, '7510'), (4098, 3, '9090'), (4099, 1, '90')])
        self.cli(*extension, error=True)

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
