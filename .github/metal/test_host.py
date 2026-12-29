import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

import host


class WorkerTest(unittest.TestCase):
    def test_timeout(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(subprocess.TimeoutExpired):
                host.run([sys.executable, '-c', 'import time; time.sleep(10)'],
                         tmp, time.monotonic() + .1)

    def test_gpu_unavailable_is_failure(self):
        with patch.object(host, 'run', side_effect=RuntimeError('exit 77')):
            self.assertFalse(host.serve('a' * 32, 'check')['ok'])

    def test_success_requires_both_checks(self):
        with patch.object(host, 'run') as run:
            self.assertTrue(host.serve('a' * 32, 'check')['ok'])
            self.assertEqual(run.call_count, 2)
            self.assertEqual(run.call_args.args[0][-1], '--metal')


if __name__ == '__main__':
    unittest.main()
