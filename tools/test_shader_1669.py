"""Generated pixel binding requirements, checked only with shader_probe --no-metal."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


class PixelBindings(unittest.TestCase):
    def test_prefix_and_volume(self):
        probe = os.environ.get("PS5_TEST_SHADER_PROBE", "build-shaders/shader_probe")
        export = (0xF800180F, 0, 0xBF810000)  # replicate v0 into RGBA
        xy = (0x7E0002F0, 0x7E0202F0)
        volume = (0xF09C0110, 0x00400000, 0xBF8C3F70)  # sample.r s0:7, s8:11
        cases = {
            "four": ((0x7E000203, *export), (4, 0)),
            "fourteen": ((0x7E00020D, *export), (14, 0)),
            "volume": ((*xy, 0x7E0402F0, *volume, *export), (0, 1)),
            "combined": ((*xy, 0x7E04020E, *volume, *export), (15, 1)),
            "missing-z": ((*xy, *volume, *export), None),
            "outside-bank": ((0x7E000220, *export), None),
        }
        with tempfile.TemporaryDirectory() as directory:
            for name, (words, expected) in cases.items():
                with self.subTest(name=name):
                    shader = Path(directory) / f"pixel-{name}.bin"
                    shader.write_bytes(struct.pack(f"<{len(words)}I", *words))
                    output = subprocess.check_output([probe, "--no-metal", shader], text=True)
                    rows = [line.split("\t") for line in output.splitlines()]
                    checks = {r[2]: r[3] for r in rows if r[0] == "R"}
                    bindings = [tuple(map(int, r[2:])) for r in rows if r[0] == "B"]
                    self.assertEqual(checks["decode"], "ok")
                    self.assertEqual(checks["direct_msl"], "ok" if expected else "failed")
                    self.assertEqual(bindings, [expected] if expected else [])
                    if expected:
                        self.assertEqual(checks["metal"], "skipped")


if __name__ == "__main__":
    unittest.main()
