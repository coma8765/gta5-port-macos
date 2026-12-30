"""Public fixtures for the owner clock, input freeze, verification order and ledger."""
import contextlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import cold_benchmark as cold


def helper(warm=False):
    value = int(not warm)
    report = dict(cache_hit=warm, total_ms=7, extract_ms=1, emit_ms=value,
                  compile_ms=value, link_ms=value, sign_ms=value)
    return subprocess.CompletedProcess([], 0, 'private-worker\n', 'ARM_PREBUILD ' + json.dumps(report))


class Owner(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.build = self.root / 'private'
        self.build.mkdir()
        self.source = self.root / 'source'
        self.source.write_bytes(b'fixture')
        self.env = {}
        self.report = {}
        self.lease = tempfile.TemporaryFile()
        self.addCleanup(self.lease.close)
        # Never touch the project lock in a fixture.
        self.mock(cold.bench, 'host_lock', return_value=contextlib.nullcontext(self.lease))

    def mock(self, module, name, **kwargs):
        manager = patch.object(module, name, **kwargs)
        self.addCleanup(manager.stop)
        return manager.start()

    def attempt(self):
        return cold.attempt(self.root / 'series', 'pathless', self.source, self.build)

    def measure(self):
        return cold.measure(self.build, self.source, self.env, self.lease, self.report)

    def clock(self):
        self.mock(cold.cold_host, 'monitor', return_value=contextlib.nullcontext({}))
        self.mock(cold.time, 'monotonic_ns', side_effect=[10, 9_000_010])
        info = dict(track='inspect', status='pass', executed=False, executable_sha256='a' * 64)
        inspection = subprocess.CompletedProcess([], 0, json.dumps(info), '')
        cold.save(self.build / 'cold.json', dict(events=[
            [s, i * 10, i * 10 + 10] for i, s in enumerate(cold.cold_stages.STAGES, 2)]))
        return self.mock(cold, 'invoke', side_effect=[inspection, helper()])

    def test_inspect_pin_path_only_exit_and_helper_timer(self):
        calls = self.clock()
        self.measure()
        first, second = calls.call_args_list
        self.assertEqual(first.args[0], [self.build / 'ps5run', 'inspect', self.source, '--json'])
        self.assertEqual(second.args[0][-4:], ['--source', self.source, '--audit', 'cold'])
        self.assertNotIn('--launch', second.args[0])
        self.assertEqual(self.env['PS5_SELECTED_EXECUTABLE_SHA256'], 'a' * 64)
        self.assertEqual(self.report['outer_ns'], 9_000_000)
        self.assertEqual(self.report['helper']['total_ms'], 7)
        self.assertEqual(sum(self.report['stages_ns'].values()), self.report['outer_ns'])
        self.assertNotIn('private', json.dumps(self.report))

    def test_nonzero_exit_even_after_printing_path(self):
        invoke = cold.invoke
        calls = self.clock()
        inspection = next(calls.side_effect)
        def run(command, *args):
            if command[1] == 'inspect':
                return inspection
            return invoke(['/bin/sh', '-c', 'echo private-worker; exit 1'], *args)
        calls.side_effect = run
        with self.assertRaises(subprocess.CalledProcessError):
            self.measure()
        self.assertNotIn('outer_ns', self.report)

    def fixture(self):
        self.mock(cold.cold_commands, 'generic_inputs', return_value={})
        self.mock(cold, 'stage', return_value=('identity', {}))
        self.mock(cold, 'environment', return_value={})
        self.mock(cold, 'freeze', return_value=dict(inputs=cold.snapshot(self.source), revision='test', sdk='test'))
        self.mock(cold, 'measure', return_value=('private-worker\n', dict(inputs={}, signed_sha256='a')))
        self.mock(cold.cold_audit, 'expected_key', return_value='expected')
        return self.mock(cold.cold_audit, 'verify', return_value=dict(sha256='a'))

    def test_changed_source_stops_before_warm_lookup(self):
        verify = self.fixture()
        self.source.write_bytes(b'changed')
        warm = self.mock(cold, 'prepare')
        self.assertEqual(self.attempt()['stage'], 'cold_verification')
        verify.assert_not_called()
        warm.assert_not_called()

    def test_independent_check_precedes_warm_rebuild(self):
        verify = self.fixture()
        def rebuild(*args):
            verify.assert_called_once()
            self.assertEqual(verify.call_args.args[1], 'expected')
            return helper(False)
        self.mock(cold, 'prepare', side_effect=rebuild)
        result = self.attempt()
        self.assertEqual((result['stage'], result['status']), ('warm_verification', 'invalid'))
        self.assertNotIn('private', json.dumps(result))

    def test_exact_limits_and_consecutive_attempts(self):
        self.assertTrue(cold.passes('animal-well', 40_000_000_000))
        self.assertFalse(cold.passes('animal-well', 40_000_000_001))
        def trial(folder, *args):
            baseline = folder.parent / 'freeze.json'
            if not baseline.exists():
                cold.save(baseline, dict(inputs='private'))
            cold.save(folder / 'generic.json', dict(freeze=cold.prebuild.digest(baseline)))
            args[-1].update(outer_ns=89_999_999_999)
        mock = self.mock(cold, 'trial', side_effect=trial)
        for n in (1, 2, 3):
            result = self.attempt()
            self.assertEqual(result['consecutive'], n)
            self.assertEqual(result['series_complete'], n == 3)
        limit = lambda *args: args[-1].update(outer_ns=90_000_000_000)
        for error, status in [(limit, 'over_limit'), (KeyboardInterrupt(), 'aborted'),
                              (ValueError('private'), 'invalid'), (SystemExit(cold.bench.BUSY), 'busy'),
                              (cold.cold_host.Contaminated({'contamination': ['load']}), 'contaminated')]:
            mock.side_effect = error
            result = self.attempt()
            self.assertEqual((result['status'], result['consecutive']), (status, 0))
            self.assertNotIn('private', json.dumps(result))
            mock.side_effect = trial
            self.assertEqual(self.attempt()['consecutive'], 1)
        (self.root / 'series/000014').mkdir(mode=0o700)  # hard interruption
        self.assertEqual(self.attempt()['consecutive'], 1)
        (self.root / 'series/freeze.json').write_text('{}')
        self.assertEqual(self.attempt()['consecutive'], 1)

    def test_cache_environment_is_not_inherited(self):
        with patch.dict(os.environ, CCC_OVERRIDE_OPTIONS='x-O3 +-O0', CCACHE_DIR='private',
                        CPATH='/private', DYLD_INSERT_LIBRARIES='private', CXXFLAGS='-O0'):
            env = cold.environment(self.root)
        self.assertEqual(env['CCACHE_DISABLE'], '1')
        self.assertFalse({'CCC_OVERRIDE_OPTIONS', 'CCACHE_DIR', 'CPATH',
                          'DYLD_INSERT_LIBRARIES', 'CXXFLAGS'} & env.keys())


if __name__ == '__main__':
    unittest.main()
