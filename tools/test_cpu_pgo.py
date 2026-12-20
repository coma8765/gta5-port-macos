import unittest
from unittest.mock import patch
from pathlib import Path

import cpu_pgo


class BenchmarkTests(unittest.TestCase):
    output = "".join(f"{name} fast={fast} median_ns=500 p95_ns=542\n"
                     for name in ("registers", "movsb", "stosb", "aliases")
                     for fast in (0, 1))

    def test_rows(self):
        rows = cpu_pgo.benchmark_rows(self.output)
        self.assertEqual(len(rows), 8)
        self.assertEqual(rows["aliases/fast=1"], 500)

    def test_bad_samples(self):
        for output in ("", self.output * 2, self.output.replace("500", "0"),
                       self.output.replace("fast=0", "disabled")):
            with self.assertRaises(ValueError):
                cpu_pgo.benchmark_rows(output)

    @patch("cpu_pgo.run")
    def test_different_cases(self, run):
        run.side_effect = [self.output, self.output.replace("aliases", "extra")]
        with self.assertRaisesRegex(ValueError, "Inconsistent"):
            cpu_pgo.compare(Path("."), 1)


if __name__ == "__main__":
    unittest.main()
