import io
import socket
import subprocess
import urllib.error
import sys
import tempfile
import time
import unittest
from unittest.mock import patch
from pathlib import Path

import host
import receive
import builder


class WorkerTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = patch.object(host, 'root', Path(folder.name))
        root.start()
        self.addCleanup(root.stop)
        build = patch.object(host, 'prepare', return_value='digest')
        build.start()
        self.addCleanup(build.stop)

    def check(self):
        return host.serve('a' * 32, 'check', '12', '34', 'c' * 64, str(int(time.time())+265))

    @patch.object(host, 'sandbox', return_value=([], None))
    def test_timeout(self, sandbox):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(subprocess.TimeoutExpired):
                host.run([sys.executable, '-c', 'import time; time.sleep(10)'],
                         tmp, time.monotonic() + .1)

    def test_build_uses_the_same_worker_without_running_gpu_probes(self):
        with patch.object(host, 'build', return_value='built') as build, patch.object(host, 'run') as run:
            result = host.serve('a'*32, 'build', '12', '34', 'c'*64, str(int(time.time())+235))
            self.assertTrue(result['ok'])
            self.assertEqual(build.call_args.args[:4], ('a'*32, '12', '34', 'c'*64))
            run.assert_not_called()

    def test_published_frames(self):
        with patch.object(host, 'measure', return_value=[[963, 10, 20, 30]]) as capture:
            reply = host.serve('a'*32, 'frames', '12', '34', 'c'*64, str(int(time.time())+265))
            self.assertEqual(reply['revision'], 'c'*64)
            self.assertEqual(reply['frames'][0][0], 963)
            host.prepare.assert_called_once()
            capture.assert_called_once()

    @patch('builder.time.sleep')
    def test_active_master_job_in_queued_workflow(self, sleep):
        name = 'Animal Well frames (master)'
        job = dict(name=name, status='in_progress', runner_name='ps5-m1-metal', run_attempt=1)
        metadata = dict(status='queued', run_attempt=1)
        with patch('builder.api', return_value=dict(jobs=[job])):
            builder.verify_active('12', metadata, name)
            for change in (dict(status='completed'), dict(run_attempt=2)):
                with self.assertRaises(ValueError):
                    builder.verify_active('12', {**metadata, **change}, name)
            for change in (dict(status='queued'), dict(name='other'), dict(runner_name='other')):
                with patch('builder.api', return_value=dict(jobs=[{**job, **change}])):
                    with self.assertRaises(ValueError):
                        builder.verify_active('12', metadata, name)

    @patch('receive.time.sleep')
    @patch('receive.urllib.request.urlopen')
    def test_bounded_metadata_retry(self, request, sleep):
        for error in [TimeoutError(), socket.timeout(), urllib.error.HTTPError('url', 504, 'timeout', {}, io.BytesIO())]:
            request.side_effect = [error, io.BytesIO(b'{"ok":true}')]
            self.assertTrue(receive.api('/test')['ok'])
            if isinstance(error, urllib.error.HTTPError):
                error.close()
        request.reset_mock()
        request.side_effect = urllib.error.HTTPError('url', 403, 'forbidden', {}, io.BytesIO())
        with self.assertRaises(urllib.error.HTTPError):
            receive.api('/test')
        self.assertEqual(request.call_count, 1)
        request.side_effect.close()
        request.reset_mock()
        request.side_effect = TimeoutError()
        with self.assertRaises(TimeoutError):
            receive.api('/test')
        self.assertEqual(request.call_count, 2)

    def test_master_source_cache_is_pinned_and_never_used_for_pr(self):
        calls = []
        def run(*args, **kwargs):
            if args[0].endswith('/curl'):
                calls.append(args[-3])
                args[-1].write_bytes(b'archive')

        with patch.object(builder, 'SCRIPTS', host.root/'runner'):
            for sha in ('a', 'a', 'b'):
                path = builder.fetch_source(run, sha*40, host.root, True)
                self.assertEqual(path.read_bytes(), b'archive')
            self.assertEqual(len(calls), 2)
            self.assertEqual(len(list((host.root/'master-source').glob('*.tar.gz'))), 1)
            builder.fetch_source(run, 'b'*40, host.root, False)
            self.assertEqual(len(calls), 3)

    def test_master_frames(self):
        with patch.object(host, 'build', return_value='d'*64), patch.object(host, 'unpack'), \
                patch.object(host.sp, 'run'), patch.object(host, 'measure', return_value=[]):
            reply = host.serve('a'*32, 'baseline', '12', '34', 'c'*64, str(int(time.time())+265))
            self.assertEqual(reply['revision'], 'd'*64)
            host.prepare.assert_not_called()

    def test_expired_build_cannot_start(self):
        with patch.object(host, 'build') as build:
            result = host.serve('a'*32, 'build', '12', '34', 'c'*64, '1000000000')
            self.assertFalse(result['ok'])
            build.assert_not_called()

    def test_gpu_unavailable_is_failure(self):
        with patch.object(host, 'run', side_effect=RuntimeError('exit 77')):
            self.assertFalse(self.check()['ok'])

    def test_success_requires_both_checks(self):
        with patch.object(host, 'run') as run:
            self.assertTrue(self.check()['ok'])
            self.assertEqual(run.call_count, 2)
            self.assertEqual(run.call_args.args[0][-1], '--metal')


if __name__ == '__main__':
    unittest.main()
