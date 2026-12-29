import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch
from pathlib import Path

import host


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
