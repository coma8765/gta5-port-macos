"""Independent helpers, private test locks and pipe barriers. No toolchain."""
import multiprocessing
import os
from pathlib import Path
from types import SimpleNamespace
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_admission as admission
import arm_prebuild as prebuild


def stub_recipe(root):
    tool = str(root / 'stub')
    return ([tool], [tool, 'unit.o'], '')


def helper(pipe, root, build, payload, capacity, label):
    os.umask(0o077)
    os.environ.pop('PS5_COLD_LEASE', None)
    admission.root = lambda: root / 'locks'
    snapshots = iter(capacity) if isinstance(capacity, tuple) else None
    prebuild.available_memory = lambda: next(snapshots) if snapshots else capacity
    admission.generation_peak = lambda: 64 << 20
    os.cpu_count = lambda: 12
    if payload == b'inodes':
        prebuild.recipe = lambda build: stub_recipe(root)
    else:
        prebuild.recipe = lambda build: ()
        prebuild.fingerprint = lambda *args, **kwargs: 'fixed'
    prebuild.read_libraries = lambda *args: []
    prebuild.read_seeds = lambda *args, **kwargs: ([], {})

    def barrier(event):
        pipe.send(event)
        if not pipe.poll(10):
            raise TimeoutError(event)
        reply = pipe.recv()
        if reply == 'fail':
            raise prebuild.Failure('cancelled')
        return reply

    # Exercise the real deadline logic without sleeping.
    clock = [0]

    def advance(_):
        reply = barrier('waiting')
        clock[0] += reply if isinstance(reply, int) else 1

    admission.time = SimpleNamespace(monotonic=lambda: clock[0], sleep=advance)
    prebuild.time = SimpleNamespace(monotonic=admission.time.monotonic, monotonic_ns=lambda: clock[0] * 10**9)

    def run(command, cwd, reason):
        if reason == 'static_signature_failed':
            assert command[1:3] == ['--verify', '--strict']
            pipe.send('verify')
            return
        assert reason == 'static_image_failed'
        command[2].write_bytes(payload)
        for path in command[4:9:2]:
            path.touch()
        return b'0 0'

    def compile_worker(build, args, rx, base, entry, stage, result, **kwargs):
        barrier('generate')
        header = stage / 'program.hpp'
        header.write_bytes(payload)
        (stage / 'shared.hpp').touch()

        def unit(path):
            assert admission.current.get() is not None
            barrier('compile')
            return 0

        if payload == b'full':
            # Virtual sizes only. Stop at the scheduler boundary.
            sizes = [16 << 20] * 12
            prebuild.header_sizes = lambda headers: sizes

            def batch(*args):
                assert len(original(*args)) == 8
                barrier('eight')
                raise prebuild.Failure('stopped')

            original = prebuild.next_batch
            prebuild.next_batch = batch
            prebuild.compile_headers([header] * 12, unit, result)
        prebuild.compile_headers([header], unit, result)
        if payload == b'long':
            barrier('compiled')
        worker = stage / 'ps5_live'
        worker.write_bytes(payload)
        worker.chmod(0o700)
        return worker

    prebuild.run = run
    prebuild.compile_worker = compile_worker
    result = {}
    try:
        prebuild.prepare(root / build, payload, result, display_label=label)
        if result['cache_hit']:
            assert result['key_wait_ms'] == clock[0] * 1000 and result['admission_ms'] == 0
        else:
            assert result['key_wait_ms'] == 0 and result['admission_ms'] == clock[0] * 1000
        pipe.send('hit' if result['cache_hit'] else 'published')
    except admission.AdmissionTimeout:
        pipe.send('timeout')
    except prebuild.Failure as exc:
        pipe.send(str(exc))


class Admission(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for build in ('a', 'b', 'c'):
            (self.root / build).mkdir()
        location = patch.object(admission, 'root', return_value=self.root / 'locks')
        location.start()
        self.addCleanup(location.stop)

    def start(self, build='a', payload=b'x', capacity=16 << 30, label=None):
        ctx = multiprocessing.get_context('spawn')
        pipe, child = ctx.Pipe()
        process = ctx.Process(target=helper, args=(child, self.root, build, payload, capacity, label))
        process.start()
        child.close()

        def cleanup():
            pipe.close()
            process.join(2)
            if process.is_alive():
                process.kill()
                process.join()
                self.fail('helper stuck')
            self.assertEqual(process.exitcode, 0)

        self.addCleanup(cleanup)
        return pipe

    def expect(self, pipe, event, reply=None):
        if reply:
            pipe.send(reply)
        self.assertTrue(pipe.poll(10), event)
        self.assertEqual(pipe.recv(), event)

    def finish(self, pipe):
        self.expect(pipe, 'compile', 'go')
        self.expect(pipe, 'published', 'go')

    def test_same_key_rechecks_publication_and_hit_bypasses_queue(self):
        first = self.start()
        self.expect(first, 'generate')
        same = self.start()
        self.expect(same, 'waiting')
        self.finish(first)
        other = self.start('b')
        self.expect(other, 'generate')
        self.expect(same, 'verify', 'go')
        self.expect(same, 'hit')
        self.finish(other)

    def test_matching_inputs_across_roots_share_small_compiles(self):
        first = self.start()
        self.expect(first, 'generate')
        second = self.start('b')
        self.expect(second, 'waiting')
        self.expect(first, 'compile', 'go')
        self.expect(second, 'generate', 'go')
        self.expect(second, 'compile', 'go')
        for pipe in (first, second):
            self.expect(pipe, 'published', 'go')

    def test_display_keys_can_share_measured_inputs(self):
        first = self.start(label='Scanout')
        self.expect(first, 'generate')
        self.expect(first, 'compile', 'go')
        second = self.start(label='Present')
        self.expect(second, 'generate')
        self.expect(second, 'compile', 'go')
        for pipe in (first, second):
            self.expect(pipe, 'published', 'go')

    def test_later_exclusive_generation_cannot_overtake(self):
        first = self.start()
        self.expect(first, 'generate')
        later = self.start('a', b'full')
        self.expect(later, 'waiting')
        self.expect(first, 'compile', 'go')
        self.expect(later, 'waiting', 'go')
        self.expect(first, 'published', 'go')
        self.expect(later, 'generate', 'go')
        self.expect(later, 'eight', 'go')
        self.expect(later, 'stopped', 'go')

    def test_completed_unit_renews_both_waits_and_coalesced_queue(self):
        first = self.start(payload=b'long')
        self.expect(first, 'generate')
        self.expect(first, 'compile', 'go')
        same = self.start(payload=b'long')
        self.expect(same, 'waiting')
        other = self.start('b', b'other')
        self.expect(other, 'waiting')
        behind = self.start('b', b'other')
        self.expect(behind, 'waiting')
        for peer in (same, other, behind):
            self.expect(peer, 'waiting', 1800)
        self.expect(first, 'compiled', 'go')
        for peer in (same, other, behind):
            self.expect(peer, 'waiting', 1)
            self.expect(peer, 'waiting', 1859)
        self.expect(first, 'published', 'go')
        self.expect(same, 'verify', 'go')
        self.expect(same, 'hit')
        self.expect(other, 'generate', 'go')
        self.finish(other)
        self.expect(behind, 'verify', 'go')
        self.expect(behind, 'hit')

    def test_distinct_object_inodes_change_real_fingerprint(self):
        tool = self.root / 'stub'
        tool.touch()
        args = stub_recipe(self.root)
        keys = []
        for name in ('a', 'b'):
            build = self.root / name
            for filename in ('ps5_live', 'ps5_native_text', 'unit.o'):
                path = build / filename
                path.write_bytes(b'x')
                os.utime(path, (100, 100))
            keys.append(prebuild.fingerprint(build, args))
        self.assertNotEqual((self.root / 'a/unit.o').stat().st_ino,
                            (self.root / 'b/unit.o').stat().st_ino)
        self.assertNotEqual(*keys)
        first = self.start('a', b'inodes')
        self.expect(first, 'generate')
        self.expect(first, 'compile', 'go')
        other = self.start('b', b'inodes')
        self.expect(other, 'waiting')
        self.expect(first, 'published', 'go')
        self.expect(other, 'generate', 'go')
        self.finish(other)

    def test_only_the_later_waiter_can_expire(self):
        first = self.start()
        self.expect(first, 'generate')
        self.expect(first, 'compile', 'go')
        later = self.start('b', b'full')
        self.expect(later, 'waiting')
        same = self.start()
        self.expect(same, 'waiting')
        self.expect(same, 'timeout', 3660)
        self.expect(later, 'waiting', 3599)
        self.expect(later, 'timeout', 2)
        self.expect(first, 'published', 'go')
        retry = self.start('b', b'full')
        self.expect(retry, 'generate')
        self.expect(retry, 'eight', 'go')
        self.expect(retry, 'stopped', 'go')

    def test_capacity_loss_after_shared_generation(self):
        first = self.start()
        self.expect(first, 'generate')
        self.expect(first, 'compile', 'go')
        second = self.start('b', capacity=(16 << 30, 0))
        self.expect(second, 'generate')
        self.expect(second, 'waiting', 'go')
        self.expect(first, 'published', 'go')
        self.expect(second, 'compile', 'go')
        self.expect(second, 'published', 'go')

    def test_unknown_and_oversized_stay_exclusive(self):
        for capacity in (0, 1 << 30):
            first = self.start('a', str(capacity).encode(), capacity)
            self.expect(first, 'generate')
            second = self.start('b', str(capacity).encode())
            self.expect(second, 'waiting')
            self.expect(first, 'compile', 'go')
            self.expect(second, 'waiting', 'go')
            self.expect(first, 'published', 'go')
            self.expect(second, 'generate', 'go')
            self.finish(second)

    def test_full_queue_cannot_double_spend(self):
        first = self.start('a', b'full')
        self.expect(first, 'generate')
        self.expect(first, 'eight', 'go')
        second = self.start('b', b'full')
        self.expect(second, 'waiting')
        later = self.start('c')
        self.expect(later, 'waiting')
        self.expect(first, 'stopped', 'go')
        self.expect(later, 'waiting', 'go')
        self.expect(second, 'generate', 'go')
        self.expect(second, 'eight', 'go')
        self.expect(second, 'stopped', 'go')
        self.expect(later, 'generate', 'go')
        self.finish(later)

    def test_smaller_snapshot_limits_combined_reservations(self):
        # Two compiler estimates fit 1088 MiB until we charge both 64 MiB peaks.
        first = self.start(capacity=2176 << 20)
        self.expect(first, 'generate')
        second = self.start('b')
        self.expect(second, 'waiting')
        self.expect(first, 'compile', 'go')
        self.expect(second, 'waiting', 'go')
        self.expect(first, 'published', 'go')
        self.expect(second, 'generate', 'go')
        self.finish(second)

    def test_cancelled_waiter_and_failed_owner(self):
        first = self.start()
        self.expect(first, 'generate')
        second = self.start('b')
        self.expect(second, 'waiting')
        same = self.start()
        self.expect(same, 'waiting')
        self.expect(same, 'cancelled', 'fail')
        self.expect(second, 'cancelled', 'fail')
        self.expect(first, 'cancelled', 'fail')
        retry = self.start()
        self.expect(retry, 'generate')
        self.finish(retry)

    def test_child_retains_ticket_and_audit_descriptor(self):
        with tempfile.TemporaryFile(dir=self.root) as audit, patch.dict(
                os.environ, PS5_COLD_LEASE=str(audit.fileno())):
            with admission.reserve(prebuild.private, dict(admission_ms=0)):
                with patch.object(subprocess, 'run') as run:
                    prebuild.capture(['stub'], self.root)
                fds = run.call_args.kwargs['pass_fds']
                self.assertEqual(fds, (audit.fileno(), admission.current.get().stream.fileno()))
                child = subprocess.Popen([sys.executable, '-B', '-c', 'input()'],
                                         stdin=subprocess.PIPE, pass_fds=fds)
            try:
                peer = self.start()
                self.expect(peer, 'waiting')
            finally:
                child.communicate(b'\n', timeout=10)
            self.assertEqual(child.returncode, 0)
            self.expect(peer, 'generate', 'go')
            self.finish(peer)

    def test_cpu_limit_counts_earlier_waiters(self):
        first = admission.Ticket(1, 2, 1, 3, 100)
        self.assertTrue(admission.Ticket(2, 1, 1, 12, 100).fits([first]))
        self.assertFalse(admission.Ticket(2, 2, 1, 12, 100).fits([first]))

    def test_unsafe_directory(self):
        admission.root().symlink_to(self.root / 'c')
        with self.assertRaises(prebuild.Failure):
            with admission.reserve(prebuild.private, dict(admission_ms=0)):
                self.fail('unsafe directory')


if __name__ == '__main__':
    unittest.main()
