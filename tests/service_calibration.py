"""Compare actual ServiceTimer records with synthetic per-thread CPU clocks."""
import os
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from service_trace import reduce_trace


class Calibration(unittest.TestCase):
    def test_interval_coverage(self):
        run = subprocess.run([fixture], env=dict(os.environ, PS5_SERVICE_TIMING="1"),
                             capture_output=True, text=True, check=True)
        snapshots = [tuple(map(int, line.split())) for line in run.stdout.splitlines()]
        records = run.stderr.splitlines()
        samples = (line.split() for line in records if line.startswith("SERVICE_NS "))
        retries = [row for row in samples if row[2] == "2"]
        self.assertEqual([row[-2:] for row in retries], [["11", "0"], ["13", "1"]])
        self.assertEqual(retries[0][1], retries[1][1])
        report = reduce_trace(records)
        self.assertIs(report["certification_allowed"], False)

        # Pin both the exclusive ledger and the current diagnostic error.
        cases = [
            ("nested", 12, 7),
            ("retry", 24, 0),
            ("before flip", 17, 19),
            ("after flip", 42, -19),
            ("worker", 60, -31),
            ("callback", 78, -41),
            ("rewind", 90, -47),
        ]
        self.assertEqual([s[0] for s in snapshots], list(range(1, len(cases) + 2)))
        self.assertEqual(len(report["intervals"]), len(cases))
        for i, (name, expected, error) in enumerate(cases):
            with self.subTest(case=name):
                flip, caller, worker = snapshots[i]
                _, next_caller, next_worker = snapshots[i + 1]
                total = (next_caller - caller) + (next_worker - worker)
                self.assertEqual(total, expected)
                interval = report["intervals"][i]
                self.assertEqual(interval["flip"], flip)
                self.assertEqual(interval["estimated_ns"] - total, error)


if __name__ == "__main__":
    fixture = sys.argv.pop(1)
    unittest.main()
