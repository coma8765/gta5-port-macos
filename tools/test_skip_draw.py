import json
import unittest

from skip_draw import intervals


def sample(t, kind="skipped"):
    return "SCOPED_CPU " + json.dumps(dict(kind=kind, engine_ns=t, elapsed_ns=2*t, services=t))


class Timing(unittest.TestCase):
    def test_startup_and_progress_excluded(self):
        log = "\n".join([sample(10**9), sample(1000100000, "progress"), sample(1001000000),
                         sample(1003000000), sample(1003000010, "summary")])
        self.assertEqual(intervals(log, 3), [(2, 1, 2), (3, 2, 4)])

    def test_invalid(self):
        for times in ([], [1], [2, 1], [1, 1], [1, 2, 3]):
            with self.assertRaises(ValueError):
                intervals("\n".join([*(sample(t) for t in times), sample(4, "summary")]), 2)


if __name__ == "__main__":
    unittest.main()
