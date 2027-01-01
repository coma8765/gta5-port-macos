"""Generated PS5S interpolation controls for the offline IR probe."""
import csv
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from test_shader_1694 import HERE, snapshot

# P1LL uses the low six bits of its second word for the input index.
P0 = (0xd742001a, 0x00020000)
P1 = (0xd742001b, 0x00020001)
FULL = (0xc8120002,)
HALF = 0x03080000
NORMAL = 0x03000000
COUNT, INPUT = 0xa1b6, 0xa191


class InterpolationTest(unittest.TestCase):
    def check(self, code, draws, expected):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "generated.ps5s"
            path.write_bytes(snapshot(code, draws))
            out = path.parent / "out"
            subprocess.run([sys.executable, "-B", HERE / "analyze_shaders.py",
                            "--probe", os.environ["PS5_TEST_SHADER_PROBE"], "--no-metal",
                            "--pixel-draws", "--out", out, path], check=True, capture_output=True)

            def rows(name):
                with (out / (name + ".csv")).open() as stream:
                    return list(csv.DictReader(stream))

            shaders = rows("shaders")
            self.assertEqual(len(shaders), len(draws) + 1)
            self.assertEqual(len({s["sha256"] for s in shaders}), 1)
            errors = {(r["shader_id"], r["phase"]): r for r in rows("translation_failures")}
            self.assertEqual(len(expected), len(shaders))
            for shader, failure in zip(shaders, expected):
                for phase in ("ir32", "ir64"):
                    key = shader["shader_id"], phase
                    if failure is None:
                        self.assertEqual(shader[phase], "ok")
                        self.assertNotIn(key, errors)
                    else:
                        pc, index = failure
                        self.assertEqual(shader[phase], "failed")
                        self.assertEqual(errors[key]["pc_bytes"], str(pc))
                        self.assertEqual(errors[key]["opcode"], "VInterpP1llF16")
                        self.assertIn(f"pixel input {index} ", errors[key]["detail"])
                        self.assertIn("without FP16_INTERP_MODE", errors[key]["detail"])

    def test_exact_input(self):
        first, second = (0, 0), (8, 1)
        self.check(P0 + P1, [
            {COUNT: 2, INPUT: HALF, INPUT+1: NORMAL},
            {COUNT: 2, INPUT: NORMAL, INPUT+1: HALF},
            {COUNT: 0x8002, INPUT: HALF, INPUT+1: HALF},
            {COUNT: 2, INPUT: HALF},  # previous draw's input 1 is stale
            {COUNT: 1, INPUT: HALF, INPUT+1: HALF},
            {INPUT: HALF, INPUT+1: HALF},
            {},
        ], [first, second, first, None, second, second, first, first])

    def test_conflicting_and_unknown(self):
        class Conflict(dict):
            def items(self):
                return [(COUNT, 1), (INPUT, NORMAL), (INPUT, HALF)]

        self.check(P0, [Conflict(), {COUNT: 33, INPUT: HALF},
                        {COUNT: 1, INPUT: HALF | 0x420}, {COUNT: 1, INPUT: HALF | 0x80000000}],
                   [(0, 0)] * 5)

    def test_full_precision(self):
        self.check(FULL, [{}, {COUNT: 1, INPUT: NORMAL}], [None] * 3)
        self.check(FULL + P1, [{COUNT: 2, INPUT: NORMAL, INPUT+1: HALF}],
                   [(4, 1), None])


if __name__ == "__main__":
    unittest.main()
