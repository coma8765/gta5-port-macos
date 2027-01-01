"""Public CI checks for the AW golden contract. No shader code or device required."""
from collections import Counter
import unittest

import check


class AnimalWell(unittest.TestCase):
    def setUp(self):
        self.rows = check.read_manifest(check.HERE / "aw.csv")

    def pixels(self, prefix):
        # Short prefixes are only selectors here. The runner matches complete identities.
        row, = (r for r in self.rows if r["sha256"].startswith(prefix))
        return bytes.fromhex(row["rgba8"])

    def test_inventory(self):
        self.assertEqual(sum(int(r["instructions"]) for r in self.rows), 19445)
        self.assertEqual(Counter(r["stage"] for r in self.rows if r["rgba8"]),
                         {"pixel": 34, "primitive": 1})
        self.assertEqual(Counter(r["stage"] for r in self.rows if r["rejection"]),
                         {"pixel": 25, "primitive": 1})
        for change in ({"records": "0"}, {"sha256": "0"*64}, {"ir64": ""}):
            with self.assertRaises(ValueError):
                check.validate([{**self.rows[0], **change}, *self.rows[1:]])
        with self.assertRaises(ValueError):
            check.validate(self.rows[:-1])

    def test_readback_controls(self):
        # Derive the texture-copy, zero, constant, partial and integer exports
        # from the fixed input bytes and clear color, independent of the translator.
        texels = bytes(17 + i*37 % 222 for i in range(32))
        self.assertEqual(self.pixels("2be86443c6e2"), texels[:16])
        self.assertEqual(self.pixels("f30341c92e80"), texels[16:])
        self.assertEqual(self.pixels("4371d005dd45"), bytes(16))
        self.assertEqual(self.pixels("b29a8180aa44"), bytes([32,64,96,128])*4)
        self.assertEqual(self.pixels("12441c7e3275"), bytes([32,0,255,128])*4)
        self.assertEqual(self.pixels("a2b415ed6495"), bytes([7,41,93,256-31])*4)
        self.assertEqual(self.pixels("cd4a4e76fed3"), bytes([7,41,93,231])*4)

    def test_vertex_interpolation(self):
        # XY project to a full triangle. UV spans [0,1] across the target.
        # The other two channels start at 1/4 and 1/2 with a slope of 1/8.
        expected = []
        for v in (.25, .75):
            for u in (.25, .75):
                expected.extend(round(255*x) for x in (u, v, .25 + u/8, .5 + v/8))
        self.assertEqual(self.pixels("1717ddd01785"), bytes(expected))

    def test_regressions_are_visible(self):
        check.compare(self.rows, reversed(self.rows), True)
        for field in ("ir32", "ir64", "msl", "bindings", "rejection", "rgba8"):
            changed = [r.copy() for r in self.rows]
            row = next(r for r in changed if r[field])
            row[field] = row[field][:-1] + ("1" if row[field][-1] != "1" else "0")
            message = r"rgba8 \(1,1\) A" if field == "rgba8" else field
            with self.assertRaisesRegex(ValueError, message):
                check.compare(self.rows, changed, True)


if __name__ == "__main__":
    unittest.main()
