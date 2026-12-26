import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import compare_flips as tool


class CompareFlips(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def frame(self, name, pixels, size="2 1"):
        path = self.root / name
        path.write_bytes(f"P6\n{size}\n255\n".encode() + bytes(pixels))
        return path

    def test_sequence(self):
        fill = self.frame("fill", [10, 32, 35] * 2)
        a = self.frame("a", [0, 0, 0, 100, 100, 100])
        b = self.frame("b", [100, 100, 100, 0, 0, 0])
        close = self.frame("close", [2, 2, 2, 102, 102, 102])
        copy = self.frame("copy", [0, 0, 0, 100, 100, 100])
        portrait = self.frame("portrait", a.read_bytes()[-6:], "1 2")
        paths = [fill, a, b, close, copy, portrait, close, fill]
        result = subprocess.check_output([sys.executable, "-B", tool.__file__, *paths])
        report = json.loads(result)
        self.assertEqual(report["candidates"], [2, 3, 6])
        frames = report["frames"]
        self.assertEqual([f["status"] for f in frames], [
            "solid", "candidate", "candidate", "similar", "duplicate",
            "candidate", "duplicate", "duplicate"])
        self.assertEqual(frames[0]["solid_rgb"], [10, 32, 35])
        self.assertEqual(frames[1]["sha256"], hashlib.sha256(a.read_bytes()).hexdigest())
        self.assertEqual(frames[3]["nearest_candidate"], 2)
        self.assertEqual(frames[3]["mean_abs_delta"], 2)
        self.assertEqual([frames[i]["duplicate_of"] for i in (4, 6, 7)], [2, 4, 1])
        self.assertEqual(tool.compare([a, close], 1)["candidates"], [1, 2])

    def test_edge_pixel_and_tile_collision(self):
        a = self.frame("a", [0] * 507 + [0, 0, 100], "17 10")
        b = self.frame("b", [0] * 504 + [0, 0, 100] + [0] * 3, "17 10")
        report = tool.compare([a, b], 0)
        self.assertEqual(report["frames"][1]["status"], "similar")
        self.assertEqual(tool.thumbnail(a.read_bytes()[-510:], 17, 10)[-1], 25)

    def test_invalid(self):
        bad = self.root / "bad"
        for data in (b"P3\n1 1\n255\n123", b"P6\n0 1\n255\n", b"P6\n1 1\n255\n12",
                     b"P6\n1 1\n255\n1234", b"P6\n1 1\n256\n123"):
            bad.write_bytes(data)
            with self.assertRaisesRegex(ValueError, "bad"):
                tool.compare([bad], 2)


if __name__ == "__main__":
    unittest.main()
