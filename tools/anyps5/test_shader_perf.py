import copy
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import shader_perf as perf
from shader_perf_aw import AW_DRAWS, _store_timings
from shader_perf_pathless import execute


def report():
    cases = [(f"aw-{i}", n) for i, n in AW_DRAWS.items()]
    cases += [(f"pixel-{i}", 1) for i in range(457)]
    return dict(profile={"version": 1}, rows=[
        dict(id=name, draws=count, cold_ms=200, persistent_ms=40, resident_ms=.01,
             resident_p95_ms=.02, input_sha256="a"*64, output_sha256="b"*64)
        for name, count in cases])


class ShaderPerfTests(unittest.TestCase):
    def test_baseline(self):
        saved = json.loads(perf.BASELINE.read_text())
        self.assertEqual(perf.compare(saved, saved), [])
        self.assertEqual(sum(AW_DRAWS.values()), 42)
        self.assertEqual(perf.summarize(saved["rows"]), saved["summary"])

    def test_missing_duplicate_and_replaced_cases(self):
        for mode in ("missing", "duplicate", "renamed"):
            before = report()
            after = copy.deepcopy(before)
            if mode == "missing":
                after["rows"].pop()
            else:
                after["rows"][-1]["id"] = "pixel-999" if mode == "renamed" else "pixel-0"
            with self.assertRaises(ValueError):
                perf.compare(before, after)

    def test_stale_wrong_and_nonfinite(self):
        for key, value in [("input_sha256", "f"*64), ("output_sha256", "f"*64),
                           ("cold_ms", float("nan")), ("persistent_ms", 0),
                           ("resident_ms", 20), ("draws", 3)]:
            after = report()
            after["rows"][0][key] = value
            with self.assertRaises(ValueError):
                perf.compare(report(), after)

    def test_tail_regression_and_noise(self):
        after = report()
        after["rows"][0]["resident_ms"] = .019
        self.assertFalse(perf.compare(report(), after))
        after["rows"][0]["cold_ms"] = 400
        self.assertEqual(perf.compare(report(), after), ["aw cold_ms p95 200 -> 400"])

    def test_worker_timings_preserve_cold_gate(self):
        worker = report()
        for row in worker["rows"][:13]:
            row.update(worker_cold_ms=100, worker_setup_ms=250)
        self.assertEqual(perf.compare(report(), worker), [])
        with self.assertRaisesRegex(ValueError, "missing worker"):
            perf.compare(worker, report())
        changed = copy.deepcopy(worker)
        changed["rows"][0]["worker_cold_ms"] = 150
        self.assertEqual(perf.compare(worker, changed), ["aw worker_cold_ms p95 100 -> 150"])
        changed["rows"][0]["cold_ms"] = 400
        self.assertEqual(perf.compare(report(), changed), ["aw cold_ms p95 200 -> 400"])
        changed["rows"][0].pop("worker_setup_ms")
        with self.assertRaisesRegex(ValueError, "worker_setup_ms"):
            perf.validate(changed["rows"])

    def test_platform_change(self):
        after = report()
        after["profile"]["version"] = 2
        with self.assertRaises(ValueError):
            perf.compare(report(), after)

    def test_aw_units_and_sequence(self):
        row = b"981,2,13000,800,1200,37,60\n"
        self.assertEqual(_store_timings(row, 981, 2)["resident_ms"], .037)
        with self.assertRaises(ValueError):
            _store_timings(row, 2020, 17)

    def test_pathless_detects_miss_or_changed_bit(self):
        with TemporaryDirectory() as tmp:
            directory = Path(tmp)
            (directory / "expected.bin").write_bytes(b"\x00\x80")
            timing = b"PREP first_ms=40 cached_ms=1 p95_ms=2\nRESIDENT exact=1\n"
            archive = b"RT_PIPELINES archive_loaded=1 requests=1 archive_hits=1\n"
            for data, log, reason in [(b"\x00\x80", timing, RuntimeError),
                                      (b"\x00\x81", timing + archive, ValueError)]:
                result = SimpleNamespace(returncode=0, stderr=log, stdout=data)
                with patch("shader_perf_pathless.subprocess.run", return_value=result), self.assertRaises(reason):
                    execute("execute_draw", directory, "persistent", directory / "archive")


if __name__ == "__main__":
    unittest.main()
