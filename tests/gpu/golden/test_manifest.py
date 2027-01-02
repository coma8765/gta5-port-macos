"""Public CI checks for the AW golden contract. No shader code or device required."""
from collections import Counter
from dataclasses import replace
import unittest
from unittest.mock import patch

import check
import graphics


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

    def test_graphics_cases(self):
        accepted = {(r["stage"], r["sha256"]): b"" for r in self.rows if r["rgba8"]}
        case = graphics.masked_constant(accepted)
        self.assertEqual(case.expected, bytes([64, 128, 255, 32])*4)
        cases = graphics.expectations([case, case, replace(case, fixture="second")])
        self.assertEqual(len(cases), 2)
        self.assertEqual(len({key[:2] for key in cases}), 1)
        changed = replace(case, expected=bytes([65])+case.expected[1:])
        with self.assertRaisesRegex(ValueError, "conflicting graphics"):
            graphics.expectations([case, changed])
        with self.assertRaisesRegex(ValueError, r"readback mismatch \(0,0\) R"):
            changed.check(case.expected)
        for invalid in (replace(case, data=b""), replace(case, pixel=case.pixel[:12])):
            with self.assertRaisesRegex(ValueError, "context:"):
                invalid.run("unused", True)

    @patch("shader_analysis.pixel_draws.subprocess.run")
    def test_graphics_outcomes(self, run):
        case = graphics.DrawCase("test", graphics.PRIMITIVE, graphics.CONSTANT, 1, 32, b"x", bytes(16),
                                 (0x10000, 0x20000))
        result = run.return_value
        result.returncode = 2
        for reason in ("context: absent draw", "translation: rejected", "metal: compile failed"):
            result.stderr = reason.encode()
            with self.assertRaisesRegex(ValueError, reason):
                case.run("probe", True)
        result.returncode = 0
        result.stdout = b"unavailable\n"
        self.assertIsNone(case.run("probe", True))
        with self.assertRaisesRegex(ValueError, "invalid draw"):
            case.run("probe", False)
        result.stdout = b"00"*16 + b"\n"
        case.check(case.run("probe", True))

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
