"""Synthetic-only tests for the private CI reporter."""
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from unittest.mock import patch

import static_benchmark as ci


def evidence():
    info = dict(reason='skip_draw_complete', executed=True, frames=0, retired_submissions=3,
                worker_create_errors=0, source_unchanged=True, source='private')
    lines = ['CPU_BACKEND native-arm64', 'ARM_STATIC_OWNER admitted=1',
             'ARM_WARM regions=0 compile_ns=0 bytes=0 wall_ns=100', 'ARM_CALLSITE private']
    for i in (1, 2, 3):
        fex = [i, 42*i, 41*i, i] + [0]*25
        lines.extend((f'ARM_NATIVE {i} {10*i} {8*i} {40*i} {10*i} 1 0 {i} 0',
                      'FEX_FRAME ' + ' '.join(map(str, fex)),
                      f'FEX_COMPILE {i} {i} {2000*i} {8*i} 0',
                      f'ARM_OWNER {i} {i} 0 {i}', f'ARM_REGIONS {i} {i} {2*i} {20*i}',
                      'SCOPED_CPU ' + json.dumps(dict(kind='skipped', services=i,
                          engine_ns=10**9+i*10**7, elapsed_ns=2*10**9+i*17*10**6))))
    lines.append('SCOPED_CPU {"kind":"summary"}')
    return info, lines


class Reporter(unittest.TestCase):
    def test_window_and_owner(self):
        report = ci.analyze(*evidence(), 3, True)
        self.assertNotIn('private', json.dumps(report))
        self.assertEqual(report['guest_engine_ms']['mean'], 10)
        self.assertEqual(report['guest_engine_ms']['over_limit'], 0)
        self.assertEqual(report['elapsed_ms']['over_limit'], 2)
        self.assertEqual(report['interval_dispatch']['arm_entries'], 16)
        self.assertEqual(report['interval_dispatch']['fex_calls'], 2)
        self.assertAlmostEqual(report['interval_dispatch']['fex_pct'], 100/9)
        self.assertEqual(report['runtime_compile']['initial_ns'], 2100)
        self.assertEqual(report['owner_total']['requests'], 3)
        self.assertEqual(report['interval_region_charges'], 40)

    def test_counters_only(self):
        info, lines = evidence()
        lines = [s for s in lines if not s.startswith(('ARM_OWNER ', 'ARM_REGIONS '))]
        self.assertNotIn('owner_total', ci.analyze(info, lines, 3, False))
        with self.assertRaises(ValueError):
            ci.analyze(info, lines, 3, True)

    def test_incomplete_or_inconsistent(self):
        info, lines = evidence()
        for missing in ('ARM_STATIC_OWNER', 'ARM_REGIONS 2', 'ARM_NATIVE 1', 'ARM_OWNER 3',
                        'FEX_FRAME 3', 'FEX_COMPILE 1', 'SCOPED_CPU'):
            with self.subTest(missing=missing), self.assertRaises(ValueError):
                ci.analyze(info, [s for s in lines if not s.startswith(missing)], 3, True)
        for old, new in (('ARM_REGIONS 2 2 4 40', 'ARM_REGIONS 2 2 4 100'),
                         ('ARM_NATIVE 1 10 8 40', 'ARM_NATIVE 1 10 8 41'),
                         ('CPU_BACKEND native-arm64', 'CPU_BACKEND unicorn')):
            with self.subTest(replaced=old), self.assertRaises(ValueError):
                ci.analyze(info, [s.replace(old, new) for s in lines], 3, True)
        with self.assertRaises(ValueError):
            ci.analyze(dict(info, source_unchanged=False), lines, 3, True)

    def test_cache_and_numeric_whitelist(self):
        def log(reuse, stage, total=6):
            return 'ARM_PREBUILD ' + json.dumps(dict(cache_hit=reuse, private='private',
                emit_ms=stage, extract_ms=1, compile_ms=stage, link_ms=stage, sign_ms=stage,
                total_ms=total))
        self.assertNotIn('private', ci.preparation(log(False, 1), False))
        self.assertTrue(ci.preparation(log(True, 0), True)['cache_hit'])
        for invalid in (log(False, 1), log(True, 1), log(True, 0, 'private'), log(True, 0, float('inf'))):
            with self.assertRaises(ValueError):
                ci.preparation(invalid, True)
        with self.assertRaises(ValueError):
            ci.preparation(log(True, 0), False)

    def test_worker_stream(self):
        # The qualification prefix has no valid frame series. Select only
        # the final worker and publish no input paths or raw stderr content.
        info, lines = evidence()
        log = '\n'.join(['CPU_BACKEND native-arm64', 'FEX_FRAME incomplete', *lines])
        script = f'import sys; print({log!r}, file=sys.stderr); print({json.dumps(info)!r})'
        prebuild = dict(cache_hit=False, total_ms=70, extract_ms=1, emit_ms=1, compile_ms=1,
                        link_ms=1, sign_ms=1)
        with tempfile.TemporaryDirectory() as name, tempfile.TemporaryFile() as lease:
            root = Path(name).resolve()
            worker = root / 'private' / 'ps5_live'
            worker.parent.mkdir()
            worker.touch()
            with patch.object(ci, 'CACHE', root), patch.object(ci, 'FLIPS', 3), \
                 patch.object(ci.skip_draw, 'command', return_value=[sys.executable, '-B', '-c', script]), \
                 patch.object(ci.subprocess, 'run') as built:
                built.return_value.stdout = str(worker)
                built.return_value.stderr = 'ARM_PREBUILD ' + json.dumps(prebuild)
                _, report = ci.run(root/'input', {}, lease)
        self.assertFalse(report['initial_under_70ms'])
        self.assertGreater(report['selection_to_first_flip_ms'], 0)
        self.assertEqual(report['total_dispatch']['frames'], 3)
        self.assertNotIn('private', json.dumps(report))

    def test_error_suppresses_url(self):
        with patch.dict(os.environ, AW_TEMPORARY_URL='invalid-token'), redirect_stderr(io.StringIO()) as out:
            self.assertEqual(ci.main(), 1)
            self.assertNotIn('invalid-token', out.getvalue())


if __name__ == '__main__':
    unittest.main()
