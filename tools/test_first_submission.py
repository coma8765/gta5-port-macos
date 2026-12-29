"""Exercise the packaged startup evidence using generated reports."""
import json
from subprocess import CompletedProcess
import unittest
from unittest.mock import patch

import first_submission


class StartupTests(unittest.TestCase):
    def measure(self, report, log, status, *, verify=True):
        result = CompletedProcess([], status, json.dumps(report), log)
        with patch.object(first_submission.subprocess, "run", return_value=result) as run:
            value = first_submission.measure("live", "image", verify_jit_refusal=verify)
            self.assertEqual(run.call_args.args[0][:4], ["live", "image", "--execute-session", "--native-arm64"])
            return value

    def test_admitted_engine(self):
        report = dict(reason="submission_ready", executed=True, graphics_submission="graphics", command_words=4,
                      frames=0, retired_submissions=0, retired_dma=0, indexed_flips=0, chain_flips=0,
                      worker_create_errors=0, service_count=2)
        timing = dict(kind="summary", engine_ns=1, dispatch_ns=2, elapsed_ns=3, services=2)
        log = "CPU_BACKEND native-arm64\nARM_COLD_OWNER admitted=1\nSCOPED_CPU " + json.dumps(timing)
        self.assertEqual(self.measure(report, log, 0)["backend"], "native-arm64")
        for bad in (log.replace("native-arm64", "fexcore"), log.replace("admitted=1", "admitted=0")):
            with self.assertRaises(ValueError):
                self.measure(report, bad, 0)

    def test_only_explicit_unsupported_host_refusal_is_unavailable(self):
        report = dict(reason="arm_runtime_unavailable", executed=False, service_count=0)
        log = "ARM_COLD_UNAVAILABLE jit_write_protection_unsupported\n"
        self.assertEqual(self.measure(report, log, 1)["status"], "unavailable")
        with self.assertRaises(RuntimeError):
            self.measure(report, log, 1, verify=False)
        for bad, stderr, code in ((dict(report, executed=True), log, 1), (dict(report, service_count=1), log, 1),
                                  (report, "ARM_COLD_UNAVAILABLE jit_allocation errno=1\n", 1), (report, log, 2)):
            with self.assertRaises(RuntimeError):
                self.measure(bad, stderr, code)


if __name__ == "__main__":
    unittest.main()
