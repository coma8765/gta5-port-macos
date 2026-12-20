"""Synthetic post-load benchmark traces. Run with python3 tools/test_cpu_bench.py."""
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

import cpu_bench as bench


class BenchmarkTest(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name) / "base.csv"
        self.trial = self.base.with_name("trial.csv")
        self.work = [3, 90, 8] + [11, 12] * 10
        self.write(self.base, self.work)

    def write(self, path, work):
        rows = [f"frame,dispatches,unicorn_us,{bench.CHARGED}"]
        for i, n in enumerate(work, 1):
            rows.append(f"{i},{n},{i * 1000},{n * 10}")
        path.write_text("\n".join(rows))

    def compare(self):
        return bench.compare(self.base, self.trial, [90, 8], 2, 20, 10, 13)

    def test_aligned_window_and_nearest_rank(self):
        self.write(self.trial, [3] * 30 + self.work)
        result = self.compare()
        self.assertEqual(result["baseline"]["cpu_ms_median"], 13.5)
        self.assertEqual(result["baseline"]["cpu_ms_p95"], 22)
        self.assertEqual(result["candidate"]["first"], 34)
        self.assertEqual(result["candidate"]["cpu_ms_p95"], 52)

    def test_invalid_windows(self):
        for work, reason in [
            ([3] * 100, "0 load markers"),
            (self.work * 2, "2 load markers"),
            (self.work[:-1], "incomplete"),
            (self.work[:-1] + [3], "outside gameplay"),
            (self.work[:-2] + [12, 11], "dispatches diverged"),
        ]:
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                self.write(self.trial, work)
                self.compare()

    def test_corrupt_or_divergent(self):
        for before, after, reason in [
            ("2,90,", "3,90,", "expected frame"),
            ("2,90,", "1,90,", "expected frame"),
            ("4000,110", "4000,111", "diverged"),
            (",4000,", ",,", "invalid unicorn_us"),
        ]:
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                self.trial.write_text(self.base.read_text().replace(before, after, 1))
                self.compare()

    def test_live_log(self):
        self.base = self.base.with_suffix(".log")
        self.trial = self.trial.with_suffix(".log")
        rows = []
        for i, n in enumerate(self.work, 1):
            rows.append(f"CPU_STUDY {i} 2 {n * 10} 5 3 1")
            rows.append("RT_FRAME " + json.dumps(dict(
                sequence=i, origin="live", status="gpu_completed", output_reused=False,
                dispatches=n, unicorn_us=500)))
        self.base.write_text("\n".join(rows))
        self.trial.write_text(self.base.read_text().replace("5 3 1", "0 3 1"))
        self.assertEqual(self.compare()["candidate"]["counter_medians"]["vex_hooks"], 0)
        self.trial.write_text("\n".join(rows[1:]))
        with self.assertRaisesRegex(ValueError, "inconsistent"):
            self.compare()
        self.trial.write_text("\n".join(rows[1::2]))
        with self.assertRaisesRegex(ValueError, "different instrumentation"):
            self.compare()
        self.base.write_text(self.trial.read_text())
        self.assertEqual(self.compare()["matched_by"], ["dispatches"])
        self.trial.with_name("exit.txt").write_text("1")
        with self.assertRaisesRegex(ValueError, "unsuccessful"):
            self.compare()


if __name__ == "__main__":
    unittest.main()
