"""Offline only. Set PS5_TEST_SHADER_PROBE to the pinned static analyzer."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
sys.path.insert(0, str(TOOLS / "anyps5"))
try:
    import volume_diagnostic as volume
finally:
    sys.path.pop(0)

PROBE = os.environ.get("PS5_TEST_SHADER_PROBE", ROOT / "build-shaders/shader_probe")


class VolumeDiagnostic(unittest.TestCase):
    def test_translation(self):
        with tempfile.TemporaryDirectory() as temp:
            primitive = Path(temp) / "primitive-volume.bin"
            primitive.write_bytes(volume.vertex())
            vertex = subprocess.check_output([PROBE, "--no-metal", primitive], text=True)
            self.assertIn("\tdirect_msl\tok\t", vertex)
            self.assertIn("\tmetal\tskipped\t", vertex)
            path = Path(temp) / "pixel-volume.bin"
            path.write_bytes(volume.PIXEL)
            state = Path(temp) / "state"
            # PS5S mode 9 and the diagnostic's fixed RGBA32Float destination.
            state.write_text("reg a1c5 9\nreg a08e f\nreg a08f f\nreg a31c 738\n"
                             "reg a1b3 2\nreg a1b4 2\n")
            output = subprocess.check_output(
                [PROBE, "--no-metal", "--pixel-inspect", state, path], text=True)
            rows = [line.split("\t") for line in output.splitlines()]
            self.assertEqual({r[2]: r[3] for r in rows if r[0] == "R"},
                             dict(decode="ok", ir32="ok", ir64="ok", direct_msl="ok", metal="skipped"))
            self.assertEqual([r[2:] for r in rows if r[0] == "B"], [["15", "1"]])
            self.assertIn("write_mask 15\n", output)
            self.assertIn("texture3d<float> image0", output)
            self.assertIn("image0.sample(state0, float3(", output)

    def test_portable_binding(self):
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "sample_view"
            env = os.environ.copy()
            if sys.platform == "darwin" and not env.get("SDKROOT"):
                env["SDKROOT"] = subprocess.check_output(
                    ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
            subprocess.run([env.get("CXX", "c++"), "-std=c++23", "-Isrc", "-Iinclude",
                            "tools/anyps5/archive_sample_view_fixture.cpp", "-o", exe],
                           cwd=ROOT, env=env, check=True)
            for depth, z, color in volume.CASES:
                with self.subTest(depth=depth, z=z):
                    user, data = volume.fixture(depth, z)
                    raw = volume.words(*user) + data
                    rgba = subprocess.check_output([exe], input=raw)
                    self.assertEqual(tuple(v / 255 for v in rgba), color)
                    short = subprocess.run([exe], input=raw[:-1], capture_output=True)
                    self.assertEqual((short.returncode, short.stderr), (1, b"missing_range\n"))

    def test_readback_comparison(self):
        for depth, z, color in volume.CASES:
            self.assertTrue(volume.draw(depth, z).startswith(b"PS5S"))
            pixels = [color if y > x else (0.,)*4 for y in range(8) for x in range(8)]
            volume.check_pixels(pixels, color)
            with self.assertRaises(ValueError):
                volume.check_pixels(pixels[:-1], color)
            pixels[56] = volume.GREEN if color == volume.RED else volume.RED
            with self.assertRaises(ValueError):
                volume.check_pixels(pixels, color)


if __name__ == "__main__":
    print("Offline checks only. Metal binding and sampled output unverified.")
    unittest.main()
