"""Synthetic service timing intervals for the strict 5 ms limit."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from service_trace import reduce_trace


def sample(before, flip, ns, completed=1, module="lib.prx"):
    return f"SERVICE_NS {before} {flip} {module} abcdefghijk {ns} {completed}\n"


class ServiceTrace(unittest.TestCase):
    def test_strict_limit_only_between_observed_flips(self):
        report = reduce_trace([
            sample(0, 0, 8_000_000),
            sample(1, 1, 4_999_999),
            "unrelated diagnostic\n",
            sample(2, 2, 1, completed=0, module=""),
            sample(2, 2, 4_999_999),
            sample(3, 3, 9_000_000),
        ])
        self.assertIn("estimates", report["note"])
        self.assertIs(report["certification_allowed"], False)
        self.assertEqual(report["startup"], dict(flip=0, samples=1, estimated_ns=8_000_000))
        self.assertEqual(report["intervals"], [
            dict(flip=1, samples=1, estimated_ns=4_999_999, violates_limit=False),
            dict(flip=2, samples=2, estimated_ns=5_000_000, violates_limit=True),
        ])
        self.assertEqual(report["tail"], dict(flip=3, samples=1, estimated_ns=9_000_000))
        self.assertEqual(report["violations"], 1)

    def test_missing_or_reversed_boundaries_invalidate_entire_report(self):
        for flips in [(), (0,), (0, 1), (1, 2, 3), (0, 1, 2, 4), (0, 1, 2, 1)]:
            with self.subTest(flips=flips), self.assertRaises(ValueError):
                reduce_trace(sample(i, flip, 10) for i, flip in enumerate(flips))

    def test_malformed_timing_cannot_be_silently_dropped(self):
        for bad in ["SERVICE_NS 1 1 lib.prx\n", sample(1, 1, -1), sample(1, 1, 1, completed=2)]:
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                reduce_trace([sample(0, 0, 1), bad, sample(1, 1, 1), sample(2, 2, 1)])


if __name__ == "__main__":
    unittest.main()
