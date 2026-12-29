import json
import unittest

from skip_draw import intervals, require_native


def sample(t, kind="skipped"):
    return "SCOPED_CPU " + json.dumps(dict(kind=kind, engine_ns=t, elapsed_ns=2*t, services=t))


class Timing(unittest.TestCase):
    def test_startup_and_progress_excluded(self):
        log = "\n".join([sample(10**9), sample(1000100000, "progress"), sample(1001000000),
                         sample(1003000000), sample(1003000010, "summary")])
        self.assertEqual(intervals(log, 3), [(2, 1, 2), (3, 2, 4)])

    def test_native_interval(self):
        def counters(n, count):
            return (f"ARM_NATIVE {n} {n} {n} {count} {n} 1 0 0 0\n"
                    f"ARM_OWNER {n} {n} 0 0\n"
                    f"FEX_FRAME {n} {100*n} {100*n}" + " 0"*26 + "\n")

        prefix = "CPU_BACKEND native-arm64\n"
        first = counters(1, 80)
        self.assertEqual(require_native(prefix + first + counters(2, 150), 2)["precompiled_pct"], 70)
        self.assertEqual(require_native(prefix + first + counters(2, 150) +
                                        counters(3, 210), 3)["precompiled_pct"], 65)
        with self.assertRaises(ValueError):
            require_native(prefix + first + counters(2, 150) + "CPU_BACKEND unicorn\n", 2)
        for log in (prefix, prefix + first, prefix + first + counters(2, 80),
                    prefix + first + counters(3, 200), prefix + first + counters(2, 210)):
            with self.assertRaises(ValueError):
                require_native(log, 2)

    def test_invalid(self):
        for times in ([], [1], [2, 1], [1, 1], [1, 2, 3]):
            with self.assertRaises(ValueError):
                intervals("\n".join([*(sample(t) for t in times), sample(4, "summary")]), 2)


if __name__ == "__main__":
    unittest.main()
