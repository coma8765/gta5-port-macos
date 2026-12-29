"""Synthetic receipts and preflight isolation. No external inputs or GPU required."""
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'tools'), str(ROOT / 'tests/runtime'), str(ROOT / 'tests/cpu')]
import arm_runtime_criteria as criteria
import arm_startup as startup
import session_matrix
from test_arm_runtime_criteria import log as counters
from test_outer_clock import log as clocks, sample


def receipt():
    return dict(status='unsupported', reason='cold_compiler_unavailable', prelinked=False,
                training_reads=0, cache_reads=0, selection_ns=10, image_ready_ns=None,
                drain_ns=80, pending=0)


def ready():
    return dict(receipt(), status='ready', reason='ok', image_ready_ns=15, first_guest_ns=90,
                first_flip_ns=100, blocking_ns=65, drain_ns=50_000_000,
                intervals=[['lookup', 15, 20, True], ['queue', 20, 40, True],
                           ['codegen', 30, 70, True], ['helper', 20, 70, True],
                           ['publish', 70, 80, True], ['helper', 80, 120, False],
                           ['queue', 100, 16_000_100, True],
                           ['codegen', 20_000_000, 37_000_000, True]])


class Startup(unittest.TestCase):
    def test_interval_union(self):
        result = startup.validate_startup(ready(), 'cold', [100, 20_000_000, 40_000_000])
        self.assertEqual(result['startup_ns'], 65)
        self.assertEqual(result['first_flip_ns'], 90)
        self.assertEqual(result['max_stall_ns'], 17_000_000)
        self.assertEqual(result['stalls_over_16ms'], 1)
        self.assertTrue(result['startup_under_70ms'])
        row = ready()
        row.update(first_flip_ns=80_000_000, drain_ns=90_000_000, blocking_ns=70_000_000)
        row['intervals'].append(['helper', 15, 70_000_015, True])
        self.assertFalse(startup.validate_startup(row, 'cold', [80_000_000])['startup_under_70ms'])

    def test_missing_or_inconsistent(self):
        spans = ready()['intervals']
        for bad in (dict(pending=1), dict(drain_ns=99), dict(selection_ns=16), dict(first_guest_ns=101),
                    dict(image_ready_ns=None), dict(intervals=spans[1:]), dict(intervals=spans[:4]+spans[5:]),
                    dict(intervals=[*spans, ['codegen', 40, 39, True]]), dict(blocking_ns=125),
                    dict(training_reads=1), dict(cache_reads=1), dict(prelinked=True), dict(first_flip_ns=True)):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                startup.validate_startup(dict(ready(), **bad), 'cold', [100])
        with self.assertRaises(ValueError):
            startup.validate_startup(ready(), 'warm', [100])
        with self.assertRaises(ValueError):
            startup.validate_startup(ready(), 'cold', [])
        for bad in ([], ['ARM_STARTUP {}', 'ARM_STARTUP {}'], ['ARM_STARTUP {"a":1,"a":2}']):
            with self.assertRaises(ValueError):
                startup.marker(bad)


class Cases(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.build = self.root / 'build'
        self.build.mkdir()
        self.binary = self.build / 'ps5_live'
        self.binary.write_bytes(b'test executable')
        self.binary.chmod(0o700)
        self.source = self.root / 'game'
        self.source.write_bytes(b'fixture')
        self.cache = self.root / 'cache'
        self.cache.mkdir()
        self.output = self.root / 'output'
        self.configure()

    def configure(self, **kwargs):
        values = dict(CMAKE_BUILD_TYPE='Release', PS5_FEXCORE='ON', PS5_ARM_NATIVE_HEADER='',
                      PS5_ARM_NATIVE_HEADERS='', PS5_FEX_STATIC_HEADER='', PS5_ARM_NATIVE_FIXTURE='OFF',
                      PS5_FEX_REGIONS_FIXTURE='OFF', PS5_CPU_PROFILE_USE='')
        values.update(kwargs)
        (self.build / 'CMakeCache.txt').write_text(''.join(f'{k}:STRING={v}\n' for k, v in values.items()))

    def run_case(self, case, row, cache=None):
        def probe(command, env, stderr, **options):
            self.assertEqual(command, [self.binary.resolve(), self.source.resolve(), '--arm-cold-preflight'])
            self.assertNotIn('PS5_FEX_CHECKED_PLAN', env)
            self.assertNotIn('DYLD_INSERT_LIBRARIES', env)
            self.assertEqual(env['PS5_EXPERIMENT_ARM_COLD'], '1')
            self.assertEqual(env['PS5_ARM_COLD_CASE'], case)
            self.assertFalse(list(Path(env['PS5_ARM_INPUT_ROOT']).iterdir()))
            self.assertEqual(bool(list(Path(env['PS5_ARM_CACHE_ROOT']).iterdir())), case == 'warm')
            stderr.write(('ARM_STARTUP ' + json.dumps(row) + '\n').encode())
            return subprocess.CompletedProcess(command, 1)
        args = ['--arm-case', case, '--build', str(self.build), '--source', str(self.source),
                '--output', str(self.output)]
        if cache:
            args.extend(['--cache-root', str(cache)])
        with patch('arm_startup.subprocess.run', side_effect=probe), redirect_stdout(io.StringIO()) as out, \
                patch.dict(os.environ, PS5_FEX_CHECKED_PLAN='hidden', DYLD_INSERT_LIBRARIES='bad'):
            code = session_matrix.main(args)
        self.assertNotIn(str(self.root), out.getvalue())
        return code, json.loads(out.getvalue())

    def test_preflight(self):
        code, report = self.run_case('cold', receipt())
        self.assertEqual(code, 1)
        self.assertFalse(report['ready'])
        self.assertIsNone(report['startup_ns'])
        log = self.output / 'stderr.log'
        with redirect_stdout(io.StringIO()) as out:
            self.assertEqual(criteria.main([str(log), '--build', str(self.build), '--arm-case', 'cold']), 1)
        self.assertEqual(report, json.loads(out.getvalue()))
        self.binary.write_bytes(b'changed')
        with self.assertRaisesRegex(ValueError, 'changed build'):
            startup.verify_preflight(self.build, log, 'cold')

    def test_build_inputs(self):
        for key in (*startup.HEADERS, 'PS5_CPU_PROFILE_USE'):
            self.configure(**{key: 'embedded'})
            with self.subTest(key=key), self.assertRaises(ValueError):
                startup.build_inventory(self.build, 'cold')
        self.configure(CMAKE_CXX_FLAGS='-fprofile-instr-use=training')
        with self.assertRaises(ValueError):
            startup.build_inventory(self.build, 'cold')
        self.configure()
        self.assertEqual(self.run_case('cold', dict(receipt(), prelinked=True))[0], 2)

    def test_seeded(self):
        (self.cache / '.hidden').write_bytes(b'profile')
        with patch('arm_startup.subprocess.run') as probe, self.assertRaisesRegex(ValueError, 'seeded'):
            startup.preflight(self.build, self.source, self.output, 'cold', self.cache)
        probe.assert_not_called()

    def test_warm(self):
        (self.cache / 'module').write_bytes(b'module')
        code, report = self.run_case('warm', dict(receipt(), reason='warm_loader_unavailable'), self.cache)
        self.assertEqual(code, 1)
        self.assertEqual(report['cache_entries'], 1)
        self.assertEqual(report['cache_reads'], 0)

    def test_control(self):
        header = self.root / 'program.hpp'
        header.write_text('fixture')
        self.configure(PS5_ARM_NATIVE_HEADER=header)
        a = sample(lag=1, cross=True)
        b = sample(2, 1, False, a[0])
        for frame, _, _ in (a, b):
            frame.update(ticket=1, slot=0, display_ticket=1, render_wait_ticket=1,
                         fast_service_returns=1, nonblack_pixels=1, queue=0, terminal_draws=1,
                         inline_draws=0, zero_draws=0, flip_offset=0)
        ref, run = self.root / 'ref', self.root / 'run'
        for directory in (ref, run):
            (directory / 'samples').mkdir(parents=True)
            (directory / 'samples' / 'one.rgba').write_bytes(b'visible')
            (directory / 'exit.txt').write_text('0')
            startup.save(directory / 'inputs.json', dict(image='guest', shaders='index', frame_lag=1,
                                                         load=1, skip=1, frames=1))
            startup.save(directory / 'options.json', {'PS5_FEX_TIMING': '0'})
            startup.save(directory / 'build.json', dict(binary=startup.digest(self.binary), header=startup.digest(header)))
            startup.save(directory / 'stdout.log', dict(reason='live_frame_limit', executed=True,
                                                        submissions_returned=2, source_unchanged=True))
            data = counters(((100, 1), (200, 0)), (50_000_000, 0))
            (directory / 'stderr.log').write_text('\n'.join(data) + '\n' + ''.join(clocks(a, b)))
        def verify():
            return startup.control(self.build, run / 'stderr.log', ref, 2, 2, criteria.assess)
        report = verify()
        self.assertEqual(report['status'], 'control')
        self.assertIsNone(report['startup'])
        self.assertFalse(report['cold_ready'])
        self.assertEqual(report['dispatch']['first_return']['fex_calls'], 1)
        (run / 'samples' / 'one.rgba').write_bytes(b'changed')
        with self.assertRaises(ValueError):
            verify()
        (run / 'samples' / 'one.rgba').write_bytes(b'visible')
        log = run / 'stderr.log'
        self.configure(PS5_ARM_WARM_HEADERS=header)
        with self.assertRaisesRegex(ValueError, 'missing warm metadata'):
            verify()
        (self.build / 'arm_modules-0.bin').write_bytes(b'metadata')
        with self.assertRaisesRegex(ValueError, 'missing warm module opt-in'):
            verify()
        startup.save(run / 'options.json', {'PS5_FEX_TIMING': '0', 'PS5_EXPERIMENT_ARM_COLD': '1'})
        with self.assertRaisesRegex(ValueError, 'module evidence'):
            verify()
        log.write_text('ARM_MODULE result=hit reason=ok lookup_ns=11 validation_ns=21 '
                       'relocation_ns=7 publication_ns=2 fixed=1 services=1\n' + log.read_text())
        self.assertEqual(verify()['module']['validation_ns'], 21)
        log.write_text(log.read_text().replace('result=hit', 'result=miss'))
        with self.assertRaisesRegex(ValueError, 'warm module unavailable'):
            verify()
        self.configure(PS5_ARM_NATIVE_HEADER=header)
        startup.save(run / 'options.json', {'PS5_FEX_TIMING': '0'})
        log.write_text('\n'.join(log.read_text().splitlines()[1:-1]))
        with self.assertRaises(ValueError):
            verify()


if __name__ == '__main__':
    unittest.main()
