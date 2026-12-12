"""Exercise CPU comparison reporting without starting a native worker."""
import json
import signal
import subprocess
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "experiments/cpu"))
import run


class Comparison(unittest.TestCase):
    def compare(self, worker, timeouts, cancellation=2, p95=2):
        def execute(cmd, **kwargs):
            if tuple(cmd[1:]) in timeouts:
                raise subprocess.TimeoutExpired(cmd, kwargs["timeout"])
            code = -signal.SIGSEGV if worker == "ps5_rosetta" and cmd[1] == "fault" else 0
            sample = dict(service_batch_us=4, batches=[dict(p50_ms=1, p95_ms=t) for t in (2, p95, 2)])
            return subprocess.CompletedProcess(cmd, code, json.dumps(sample).encode(), b"")

        report = {}
        with patch.object(run, "ipc", return_value=5), patch.object(run, "cancel", return_value=cancellation), \
                patch.object(subprocess, "run", side_effect=execute):
            run.compare(Path(worker), report)
        return report

    def test_invalid_timing(self):
        # 0.5 ms is below the worker double's 1 ms median.
        for value in (-1, float("nan"), float("inf"), False, 0.5):
            with self.subTest(value=value):
                report = self.compare("ps5_unicorn", set(), p95=value)
                self.assertEqual(report["reason"], "mapped_bench")
                self.assertNotIn("timing", report)
                json.dumps(report, allow_nan=False)

    def test_threads_timeout(self):
        report = self.compare("ps5_unicorn", {("threads",)})
        self.assertEqual(report["status"], "fail")
        self.assertEqual(report["reason"], "mapped_threads")
        self.assertEqual(report["mapped"]["threads"], "timeout")
        self.assertEqual(report["mapped"]["tls"], "pass")
        self.assertEqual(report["mapped"]["fault"], "pass")
        self.assertEqual(report["timing"], "continue")

    def test_timeout_preserves_prior_failures_and_continues_linked(self):
        report = self.compare("ps5_rosetta", {("bench",), ("tls", "linked")}, cancellation=110)
        self.assertEqual(report["failures"], ["cancellation", "mapped_bench", "linked_tls",
                                              "unmediated_host_access"])
        self.assertEqual(report["linked"]["fault"], "host_sigsegv")
        self.assertIn("batches", report["linked"])


if __name__ == "__main__":
    unittest.main()
