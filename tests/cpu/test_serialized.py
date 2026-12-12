"""Check the experiment report independently of CPU availability."""
import json
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch

import serialized

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = json.loads((ROOT / "docs/plan/ps5-macos-platform/result.schema.json").read_text())


def worker(command, timeout):
    if command[0].name == "cpu_test":
        return b'{"contexts_started":2,"cancellation_ms":0.2}'
    if command[1] in ("bench", "bench-pair"):
        pair = command[1] == "bench-pair"
        batch = dict(p50_ms=3, p95_ms=12 if pair else 8, switches=4000 if pair else 0)
        return json.dumps(dict(mode="serialized_pair" if pair else "single", contexts=2 if pair else 1,
                               service_batch_us=5, batches=[batch] * 3))
    return b""


class SerializedReport(unittest.TestCase):
    def result(self, side_effect, status, reason, stage):
        with patch("subprocess.check_output", side_effect=side_effect):
            report = serialized.measure(Path("build"))
        for field in SCHEMA["required"]:
            value = report[field]
            spec = SCHEMA["properties"][field]
            if "const" in spec:
                self.assertEqual(value, spec["const"])
            if "enum" in spec:
                self.assertIn(value, spec["enum"])
            if spec.get("type") == "string":
                self.assertIsInstance(value, str)
                self.assertGreaterEqual(len(value), spec["minLength"])
        self.assertEqual((report["status"], report["reason"], report["last_stage"]),
                         (status, reason, stage))
        return report

    def test_success(self):
        report = self.result(worker, "pass", "ok", "benchmark_complete")
        self.assertEqual(report["baseline"]["timing"], "within_target")
        self.assertEqual(report["benchmark"]["timing"], "profile")
        self.assertEqual(report["worst_p95_ms"], 12)

    def reject_sample(self, mode, field, value):
        def invalid(command, timeout):
            result = worker(command, timeout)
            if command[-1] != mode:
                return result
            sample = json.loads(result)
            # A single bad middle batch can be hidden by max().
            target = sample if field == "service_batch_us" else sample["batches"][1]
            target[field] = value
            return json.dumps(sample)

        with self.subTest(mode=mode, field=field, value=value):
            stage = "baseline_complete" if mode == "bench-pair" else "scheduling_complete"
            report = self.result(invalid, "fail", "invalid_worker_result", stage)
            self.assertNotIn("timing", report)
            json.dumps(report, allow_nan=False)

    def test_qualification_gate(self):
        config = dict(version="2.1.4", build="Release", page_size=16384, compiler="test")
        cases = [
            (0, "run", "run", "", "pass", "ok"),
            (0, "skipped", "run", "", "blocked", "missing_controls"),
            (0, "notrun", "run", "", "blocked", "missing_controls"),
            (8, "notrun", "run", "", "blocked", "missing_controls"),
            (8, "notrun", "fail", "", "fail", "control_failed"),
            (8, "notrun", "run", "<failure/>", "fail", "control_failed"),
            (0, "notrun", "run", "<error/>", "fail", "control_failed"),
            (8, "run", "run", "", "fail", "control_failed"),
            (1, "notrun", "run", "", "fail", "control_failed"),
            (1, None, None, "", "fail", "qualification_failed"),
        ]
        for code, startup, cpu, detail, expected, reason in cases:
            def controls(command, **kwargs):
                if startup is not None:
                    statuses = {"runtime.startup": startup, "cpu_control": cpu}
                    rows = "".join(f'<testcase name="{name}" status="{statuses.get(name, "run")}">'
                                   f'{detail if name == "cpu_control" else ""}</testcase>'
                                   for name in serialized.CONTROLS)
                    command[-1].write_text(f"<testsuite>{rows}</testsuite>")
                return subprocess.CompletedProcess(command, code)

            with self.subTest(code=code, startup=startup, cpu=cpu, detail=detail), \
                    patch("platform.machine", return_value="arm64"), \
                    patch("platform.mac_ver", return_value=("26", (), "")), \
                    patch("subprocess.check_output", return_value=json.dumps(config)), \
                    patch("subprocess.run", side_effect=controls), \
                    patch("serialized.measure", return_value=dict(status="pass", reason="ok",
                          baseline={"worst_p95_ms": 17}, benchmark={"worst_p95_ms": 8})) as measure:
                report = serialized.qualify(Path("build"))
                self.assertEqual(report["status"], expected)
                self.assertEqual(report["reason"], reason)
                self.assertFalse(report["private_eligible"])
                if expected == "pass":
                    self.assertEqual(report["real_time"], "over_budget")
                else:
                    measure.assert_not_called()
                    self.assertNotIn("real_time", report)

    def test_invalid_timing(self):
        for value in (-1, float("nan"), float("inf"), False):
            for field in ("p50_ms", "p95_ms", "service_batch_us"):
                self.reject_sample("bench-pair", field, value)
        for mode in ("bench", "bench-pair"):
            self.reject_sample(mode, "p95_ms", 2.5)  # Below the 3 ms median.

    def test_invalid_switches(self):
        for mode in ("bench", "bench-pair"):
            for value in (float("nan"), float("inf"), 2000.5, False, True, 0.0, 4000.0):
                self.reject_sample(mode, "switches", value)
        self.reject_sample("bench", "switches", 1)
        self.reject_sample("bench-pair", "switches", 1999)

    def test_prerequisites(self):
        self.result(FileNotFoundError(), "blocked", "missing_worker", "none")
        self.result(subprocess.CalledProcessError(77, "worker"), "blocked", "host_unavailable", "none")

    def test_timeout_and_failure(self):
        self.result(subprocess.TimeoutExpired("smoke", 10), "fail", "worker_timeout", "none")

        def fail_seed(command, timeout):
            if command[-1] == "32":
                raise subprocess.CalledProcessError(1, command)
            return worker(command, timeout)

        report = self.result(fail_seed, "fail", "worker_failed", "cancellations_complete")
        self.assertEqual(report["failing_seed"], 32)


if __name__ == "__main__":
    unittest.main()
