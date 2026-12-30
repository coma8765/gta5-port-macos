"""Generated native checkpoint records with no game, signature, GPU or launcher dependency."""
from hashlib import sha256
import json
from pathlib import Path
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

import reference_replay as replay


class ReplayTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.worker, self.source = self.root / 'worker', self.root / 'source'
        self.worker.write_bytes(b'worker')
        self.source.mkdir()
        self.args = SimpleNamespace(worker=self.worker, source=self.source, ps5run='inspect',
                                    wait=0, calls=5, submissions=None, first_packet=False, revision='a' * 40,
                                    stimulus=self.root / 'input',
                                    control=self.root / 'control', candidate=self.root / 'candidate')
        self.runs = 0

    def capture(self, path, modify=lambda data, number: data):
        self.args.output = path

        def run(command, *, stdout, stderr, env, pass_fds, **kwargs):
            self.assertEqual(len(pass_fds), 1)
            if command[0] == '/usr/bin/codesign':
                return
            if command[0] == 'inspect':
                stdout.write(json.dumps(dict(executable_sha256='e' * 64, schema_version=1,
                                             track='inspect', status='pass', executed=False)).encode())
                return
            self.assertEqual(env['PS5_SELECTED_EXECUTABLE_SHA256'], 'e' * 64)
            self.assertEqual(env['PS5_FEX_TIMING'], '1')
            self.assertEqual(command[0], self.worker)
            if self.args.first_packet:
                self.assertIn('--capture-submission', command)
                self.assertEqual(kwargs['input'], b'')
                self.runs += 1
                data = struct.pack('<4s4IQIQII', b'PS5S', 1, 2, 1, 1, 0x1000, 0, 0x2000, 1, 3) + bytes(24)
                command[-1].write_bytes(data + struct.pack('<I', zlib.crc32(data)))
                stdout.write(json.dumps(dict(reason='scoped_submission_pending_execution', executed=True,
                                             worker_create_errors=0, source_unchanged=True, capture_file='saved',
                                             retired_submissions=0, suspend_points=0, guest_queue=0, command_words=1)).encode())
                stats = dict(native_instructions=9, fallback_instructions=0, fallback_calls=0,
                             fallback_ns=0, dispatches=1)
                data = ('CPU_BACKEND native-arm64\nARM_STATIC_OWNER admitted=1\n'
                        'ARM_CHECKED_SUMMARY owners=1 native_charges=9\n'
                        f'elapsed={self.runs}\nFEX_STATS {json.dumps(stats)}\n')
                stderr.write(modify(data, self.runs).encode())
                return SimpleNamespace(returncode=1)
            self.assertEqual(kwargs['input'], self.args.stimulus.read_bytes())
            self.assertEqual(len(kwargs['input']), 8)
            self.assertIn('--stop-after-checkpoint', command)
            self.runs += 1
            seq = self.args.submissions or 0
            frame = [seq, 104, 100, 3] + [0] * 29
            frame[19], frame[22] = 1, 2
            stats = dict(native_instructions=100, native_calls=3, fallback_instructions=2, fallback_ns=7,
                         fallback_calls=1, dispatches=8)
            out = dict(executed=True, reason='checkpoint_saved', worker_create_errors=0,
                       service_count=5, retired_submissions=seq, command_words=4 if seq else 0,
                       graphics_submission='graphics' if seq else 'not_reached', guest_pc=14)
            stdout.write(json.dumps(out).encode())
            commands = sha256(b'commands' if seq else b'').hexdigest()
            data = (f"checkpoint_inputs_sha256={'d' * 64}\nCPU_BACKEND native-arm64\n"
                    "ARM_STATIC_OWNER admitted=1\ncheckpoint_cpu_end=36\n"
                    f"checkpoint_save_ms={self.runs} calls=5 events=6\n"
                    f"ARM_OWNER {seq} 9 0 3\nARM_NATIVE {seq} 9 6 98 7 1 0 2 1\n"
                    f"FEX_FRAME {' '.join(map(str, frame))}\n"
                    "checkpoint_arm_admitted=1 fex_reference_paths=1\n"
                    "ARM_CHECKED_SUMMARY requests=3 owners=9 native_charges=98 "
                    "checked_retired=2 missing=1 refusals=0\n"
                    'FEX_FALLBACK total {"normal.unsupported":[1,2,7]}\n'
                    f"FEX_STATS {json.dumps(stats)}\n"
                    f"checkpoint_observed=6 sequence_sha256={'f' * 64} submissions={seq} "
                    f"commands_sha256={commands}\n")
            stderr.write(modify(data, self.runs).encode())
            # UUID and provider clock can differ. All guest bytes must match.
            payload = sha256(self.worker.read_bytes()).digest() + b'CPU!' + bytes([self.runs])
            state = command[command.index('--checkpoint-save') + 1]
            state.write_bytes(payload + sha256(payload).digest())

        with patch.object(replay, 'host_lock', return_value=tempfile.TemporaryFile()), \
                patch.object(replay.subprocess, 'run', run):
            replay.capture(self.args)

    def test_equivalent_worker_and_distinct_costs(self):
        self.capture(self.args.control)
        result = replay.freeze(self.args)
        self.assertEqual((result['total_charges'], result['native_charges'], result['checked_retired'],
                          result['reference_calls'], result['reference_charges']), (104, 98, 2, 1, 2))
        self.worker.write_bytes(b'new worker')
        self.args.revision = 'b' * 64
        self.capture(self.args.candidate)
        self.assertEqual(replay.verify(self.args)['status'], 'matched')
        with self.assertRaises(FileExistsError):
            replay.freeze(self.args)
        self.args.candidate = self.args.control
        with self.assertRaisesRegex(replay.Inconclusive, 'reused'):
            replay.verify(self.args)

    def test_changed_stimulus(self):
        self.capture(self.args.control)
        replay.freeze(self.args)
        self.args.stimulus = self.root / 'other-input'
        self.capture(self.args.candidate)
        with self.assertRaisesRegex(replay.Inconclusive, 'unmatched stimulus'):
            replay.verify(self.args)
        self.args.stimulus.write_bytes(b'')
        with self.assertRaisesRegex(replay.Inconclusive, 'private replay input'):
            self.capture(self.root / 'bad')

    def test_packet_pair_does_not_imply_retirement(self):
        self.args.first_packet, self.args.calls, self.args.stimulus = True, None, None
        self.args.source = self.root / 'package'
        self.args.source.write_bytes(b'package')
        self.capture(self.args.control)
        result = replay.freeze(self.args)
        self.assertEqual((result['packet_words'], result['submissions']), (1, 0))
        self.capture(self.args.candidate)
        self.assertEqual(replay.verify(self.args)['status'], 'matched')
        (self.args.candidate / '1/submission.ps5s').write_bytes(b'broken')
        with self.assertRaisesRegex(replay.Inconclusive, 'changed or duplicate'):
            replay.verify(self.args)
        self.capture(self.root / 'empty', lambda s, _: s.replace('native_charges=9', 'native_charges=0'))
        with self.assertRaisesRegex(replay.Inconclusive, 'missing static execution'):
            replay.read_pair(self.root / 'empty')

    def test_changed_command_and_zero_submissions(self):
        self.args.calls, self.args.submissions = None, 1
        self.capture(self.args.control)
        replay.freeze(self.args)
        self.capture(self.args.candidate, lambda s, _: s.replace(sha256(b'commands').hexdigest(), 'c' * 64))
        self.assertEqual(replay.verify(self.args), dict(status='mismatch', field='commands'))
        missing = self.root / 'missing'
        self.capture(missing, lambda s, _: s.replace('submissions=1', 'submissions=0'))
        with self.assertRaisesRegex(replay.Inconclusive, 'incomplete'):
            replay.read_pair(missing)

    def test_equal_service_count_is_not_equal_retired_work(self):
        self.capture(self.args.control)
        replay.freeze(self.args)

        def extra_native(data, number):
            return (data.replace('104 100 3', '105 101 3').replace('6 98 7', '6 99 7')
                    .replace('native_charges=98', 'native_charges=99')
                    .replace('"native_instructions": 100', '"native_instructions": 101'))

        self.capture(self.args.candidate, extra_native)
        self.assertEqual(replay.verify(self.args), dict(status='mismatch', field='total_charges'))

    def test_reject_incomplete_or_irreproducible_controls(self):
        cases = [('calls=5', 'calls=4'), ('admitted=1', 'admitted=0'),
                 ('observed=6', 'observed=4'), ('checked_retired=2', 'checked_retired=3'),
                 ('reference_paths=1', 'reference_paths=0'), ('events=6', 'events=4'),
                 ('sequence_sha256=' + 'f' * 64, 'sequence_sha256=' + 'c' * 64),
                 ('missing=1', 'missing=0'), ('checkpoint_cpu_end=36', 'checkpoint_cpu_end=35')]
        for i, (before, after) in enumerate(cases):
            with self.subTest(before=before):
                folder = self.root / str(i)
                self.args.control = folder
                self.capture(folder, lambda s, n: s if n % 2 else s.replace(before, after))
                with self.assertRaises(ValueError):
                    replay.freeze(self.args)
                self.assertFalse((folder / 'frozen.json').exists())

    def test_duplicate_observation(self):
        self.capture(self.args.control, lambda s, _: s.replace('checkpoint_save_ms=2', 'checkpoint_save_ms=1'))
        with self.assertRaisesRegex(replay.Inconclusive, 'duplicate'):
            replay.freeze(self.args)

    def test_archive_damage_is_inconclusive(self):
        self.capture(self.args.control)
        state = self.args.control / '2/guest.ps5state'
        with state.open('r+b') as file:
            file.seek(33)
            file.write(b'X')
        with self.assertRaisesRegex(replay.Inconclusive, 'checksum mismatch'):
            replay.freeze(self.args)


if __name__ == '__main__':
    unittest.main()
