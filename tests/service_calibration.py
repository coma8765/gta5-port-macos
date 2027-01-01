"""Compare actual ServiceTimer records with synthetic per-thread CPU clocks."""
import os
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from service_trace import reduce_trace


class Calibration(unittest.TestCase):
    def test_callbacks(self):
        def run(setting):
            env = dict(os.environ, PS5_SERVICE_TIMING="1", PS5_CALLBACK_TIMING=setting)
            return subprocess.run([fixture], env=env, capture_output=True, text=True, check=True)

        disabled = subprocess.run([fixture], env=dict(os.environ, PS5_SERVICE_TIMING="0", PS5_CALLBACK_TIMING="0"),
                                  capture_output=True, text=True, check=True)
        self.assertEqual(disabled.stderr, "REWIND_NS 7 47\n")
        off, on = run("10"), run("1")
        self.assertEqual(off.stdout, on.stdout)
        records = on.stderr.splitlines()
        self.assertEqual(off.stderr.splitlines(), [r for r in records if not r.startswith("CALLBACK_")])
        rows = {}
        for line in records:
            if line.startswith("CALLBACK_TOTAL "):
                row = dict(field.split("=") for field in line.split()[1:])
                key = row.pop("phase"), row.pop("family")
                self.assertNotIn(key, rows)
                rows[key] = r = {k: int(v) for k, v in row.items()}
                self.assertEqual(r["requests"] + r["carried"],
                                 r["native"] + r["completed"] + r["cancelled"] + r["pending"])
        self.assertEqual(len(rows), 22)

        def expect(phase, family, **fields):
            self.assertEqual({k: v for k, v in rows[phase, family].items() if v}, fields)

        expect("startup", "json")
        expect("startup", "qsort", requests=1, prepared=1, guest_requests=1, invocations=1, returns=1, completed=1,
               entries=1, resumes=1, entry_cpu_ns=37, resume_cpu_ns=41, unverified_key=1,
               slices=1, engine_wall_ns=17, handoffs=1)
        expect("startup", "once", requests=1, native=1, entries=2, parks=1, retries=1)
        expect("startup", "bsearch", requests=2, prepared=3, guest_requests=2, invocations=2, returns=2, completed=1,
               entries=2, resumes=2, pending=1, nested=1, slices=3, engine_wall_ns=31)
        expect("steady", "bsearch", carried=1, invocations=1, returns=1, resumes=1, completed=1,
               slices=1, engine_wall_ns=19)
        expect("steady", "notification", carried=1, returns=1, unmatched=1, resumes=2,
               completed=1, slices=1, engine_wall_ns=23)
        expect("steady", "growth", requests=1, entries=1, prepared=1, guest_requests=1, invocations=1, cancelled=1,
               slices=1, engine_wall_ns=29)
        expect("steady", "json", requests=1, entries=1, prepared=1, cancelled=1)
        expect("steady", "finalize", requests=1, entries=1, prepared=1, guest_requests=1, invocations=1, pending=1,
               slices=1, engine_wall_ns=31)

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
