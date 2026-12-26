"""Synthetic ARM profile training checks. Never run a launcher or a profile tool."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import arm_profile


class WindowTests(unittest.TestCase):
    def test_cmake_window(self):
        for window in ('', '1:2', '4294967294:4294967295', '0:2', '1:1', '2:1', '-1:3',
                       '1:02', '01:2', '1', '1:2:3', '1:2x', '1:4294967296'):
            with self.subTest(window=window):
                result = subprocess.run([
                    'cmake', '-DPS5_FEXCORE=ON', '-DPS5_ARM_NATIVE_HEADER=fixture.hpp',
                    '-DPS5_CPU_PROFILE_GENERATE=ON', '-DPS5_CPU_AUTO_PGO=OFF',
                    f'-DPS5_ARM_PROFILE_WINDOW={window}', '-P', ROOT / 'src/cpu/profile_window.cmake',
                ], capture_output=True, text=True)
                if window in ('', '1:2', '4294967294:4294967295'):
                    self.assertEqual(result.returncode, 0, result.stderr)
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn('PS5_ARM_PROFILE_WINDOW requires', result.stderr)


def frame(n, **changes):
    row = dict(sequence=n, ticket=n, slot=0, queue=1, display_ticket=n, render_wait_ticket=0,
               dispatches=4, fast_service_returns=3, nonblack_pixels=8, terminal_draws=1,
               inline_draws=0, zero_draws=0, flip_offset=0, frame_lag=0, cross_frame=False)
    row.update(changes)
    return 'RT_FRAME ' + json.dumps(row) + '\n'


RESET = 'ARM_PROFILE_RESET 1\n'
DUMP = 'ARM_PROFILE_DUMP 3 0\n'
LOG = 'CPU_BACKEND fexcore\n' + ''.join(
    f'FEX_FRAME {n} {15*n} {6*n} {3*n}\n'
    f'ARM_NATIVE {n} {4*n} {n} {4*n} {2*n} 1 0 {2*n} 0\n'
    + {1: RESET, 3: DUMP}.get(n, '') + frame(n)
    for n in (1, 2, 3)) + 'ARM_NATIVE_THREADS workers=1 handoffs=3 gpu_owner_runs=0\n'


class TrainingTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        live = self.root / 'ps5_live'
        live.touch(mode=0o700)
        header = self.root / 'fixture.hpp'
        header.touch()
        self.cache = self.root / 'CMakeCache.txt'
        self.cache.write_text('PS5_ARM_PROFILE_WINDOW:STRING=1:3\n'
                              'PS5_CPU_PROFILE_GENERATE:BOOL=ON\nPS5_CPU_AUTO_PGO:BOOL=OFF\n'
                              f'PS5_ARM_NATIVE_HEADER:FILEPATH={header}\nPS5_FEXCORE:BOOL=ON\n')
        self.reference = self.root / 'reference.log'
        self.reference.write_text(''.join(frame(n, unicorn_us=99) for n in range(1, 5)))
        self.command = [str(live), '--execute-launch', '--experimental-realtime',
                        '--experimental-fexcore', '--realtime-frames', '3']
        self.pid = 701
        self.log = LOG
        self.status = 0
        self.raw = 'ok'
        self.merges = []
        self.publish = 'ok'
        self.launches = 0
        self.index = 0

    def launch(self, command, *, stderr, env, **kwargs):
        self.launches += 1
        self.assertEqual(list(map(str, command)), self.command)
        self.assertEqual(env['PS5_EXPERIMENT_ARM_NATIVE'], '1')
        stderr.write(self.log)
        profile = env['LLVM_PROFILE_FILE']
        self.assertIn('%p', profile)
        self.parent = Path(profile.replace('%p', str(self.pid)))
        self.child = Path(profile.replace('%p', str(self.pid + 1)))
        self.child.write_bytes(b'child')
        if self.raw == 'link':
            self.parent.symlink_to(self.child)
        elif self.raw == 'hardlink':
            os.link(self.child, self.parent)
        elif self.raw != 'missing':
            self.parent.write_bytes(b'' if self.raw == 'empty' else b'parent')
        if self.raw == 'pid':
            (self.out / 'pid').write_text('existing')
        return SimpleNamespace(pid=self.pid, wait=lambda: self.status)

    def profdata(self, command, *, check, **kwargs):
        self.assertTrue(check)
        argv = list(map(str, command))
        self.assertEqual(argv[:2], ['xcrun', 'llvm-profdata'])
        if self.publish == argv[2]:
            raise subprocess.CalledProcessError(1, command)
        if argv[2] == 'merge':
            self.merges.append(argv)
            result = Path(argv[argv.index('-o') + 1])
            result.write_bytes(b'merged')
        else:
            self.assertEqual(argv[2], 'show')
            if self.publish == 'collision':
                (self.out / 'cpu.profdata').write_bytes(b'existing')
        return subprocess.CompletedProcess(argv, 0)

    def invoke(self, *, command=None, output=None, window='1:3', enabled='1'):
        self.index += 1
        self.out = output or self.root / f'trial-{self.index}'
        args = ['--window', window, '--reference', str(self.reference), '--output', str(self.out),
                '--', *(command or self.command)]
        with patch.dict(os.environ, {'PS5_EXPERIMENT_ARM_NATIVE': enabled}, clear=True), \
                patch.object(subprocess, 'Popen', self.launch), patch.object(subprocess, 'run', self.profdata), \
                redirect_stderr(StringIO()), redirect_stdout(StringIO()):
            try:
                return arm_profile.main(args)
            except SystemExit as exc:
                return exc.code

    def test_only_launcher_profile_is_merged(self):
        self.assertEqual(self.invoke(), 0)
        self.assertEqual(self.launches, 1)
        self.assertEqual(len(self.merges), 1)
        args = self.merges[0]
        self.assertEqual(args[args.index('-o')+2:], [str(self.parent)])
        self.assertEqual((self.out / 'pid').read_text().strip(), str(self.pid))
        self.assertEqual(self.parent, self.out / f'train-{self.pid}.profraw')
        self.assertEqual(self.child.read_bytes(), b'child')
        self.assertEqual((self.out / 'cpu.profdata').read_bytes(), b'merged')
        self.assertNotEqual(self.invoke(output=self.out), 0)
        self.assertEqual(self.launches, 1)
        self.assertEqual(len(self.merges), 1)
        self.assertEqual((self.out / 'cpu.profdata').read_bytes(), b'merged')

    def test_preflight(self):
        for window in ('0:3', '3:3', '3:1', '1:03', '1:4294967296'):
            with self.subTest(window=window):
                self.assertNotEqual(self.invoke(window=window), 0)
        self.assertNotEqual(self.invoke(enabled='0'), 0)
        self.assertNotEqual(self.invoke(output=self.root / 'trial-%p'), 0)
        self.assertNotEqual(self.invoke(command=[*self.command[:-1], '4']), 0)
        self.assertNotEqual(self.invoke(command=[*self.command, '--realtime-frames', '3']), 0)
        self.assertNotEqual(self.invoke(command=self.command[:-2]), 0)
        self.cache.write_text(self.cache.read_text().replace('1:3', '2:3'))
        self.assertNotEqual(self.invoke(), 0)
        self.assertEqual(self.launches, 0)
        self.assertFalse(self.merges)

    def test_atomic_publication(self):
        for self.publish in ('merge', 'show'):
            self.assertNotEqual(self.invoke(), 0)
            self.assertFalse((self.out / 'cpu.profdata').exists())
        self.publish = 'collision'
        self.assertNotEqual(self.invoke(), 0)
        self.assertEqual((self.out / 'cpu.profdata').read_bytes(), b'existing')

    def test_bad_markers(self):
        for replacement in (RESET + RESET, '', 'ARM_PROFILE_RESET 2\n'):
            self.log = LOG.replace(RESET, replacement)
            self.assertNotEqual(self.invoke(), 0)
        for replacement in (DUMP + DUMP, '', 'ARM_PROFILE_DUMP 3 -1\n', 'ARM_PROFILE_DUMP 2 0\n'):
            self.log = LOG.replace(DUMP, replacement)
            self.assertNotEqual(self.invoke(), 0)
        self.log = RESET + LOG.replace(RESET, '')
        self.assertNotEqual(self.invoke(), 0)
        self.assertFalse(self.merges)

    def test_qualification_reports(self):
        marker = 'ARM_NATIVE_THREADS workers=1 handoffs=0 gpu_owner_runs=0\n'
        self.log = marker + LOG
        self.assertNotEqual(self.invoke(), 0)
        self.assertFalse(self.merges)
        self.log = ('[cpu_test] ' + marker) * 100 + LOG
        self.assertEqual(self.invoke(), 0)
        self.assertEqual(len(self.merges), 1)

    def test_exact_prefix(self):
        for bad in ('', frame(1), frame(2, dispatches=5), frame(2, cross_frame=0), frame(2, queue=9)):
            self.log = LOG.replace(frame(2), bad)
            self.assertNotEqual(self.invoke(), 0)
        self.log = LOG + frame(4)
        self.assertNotEqual(self.invoke(), 0)
        self.log = LOG.replace('ARM_NATIVE 2 ', 'ARM_NATIVE 3 ')
        self.assertNotEqual(self.invoke(), 0)
        self.log = LOG
        self.reference.write_text(frame(1) + frame(2))
        self.assertNotEqual(self.invoke(), 0)
        self.assertFalse(self.merges)

    def test_incomplete_launcher(self):
        for self.raw in ('missing', 'empty', 'link', 'hardlink'):
            with self.subTest(raw=self.raw):
                self.assertNotEqual(self.invoke(), 0)
        self.raw = 'pid'
        self.assertNotEqual(self.invoke(), 0)
        self.assertEqual((self.out / 'pid').read_text(), 'existing')
        self.raw = 'ok'
        self.status = 1
        self.assertNotEqual(self.invoke(), 0)
        self.assertFalse(self.merges)


if __name__ == '__main__':
    unittest.main()
