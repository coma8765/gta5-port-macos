import unittest

from fex_loops import rank


class Window(unittest.TestCase):
    rows = ["FEX_EDGE 40 42 90 100", "FEX_ARMS 40 20 42 10 90",
            "FEX_ARMS a b b 3 0", "FEX_ARMS f f f 10 0",
            "FEX_ARMS 90 60 60 20 0", "FEX_WINDOW 8 10 4 complete"]

    def test_rank(self):
        self.assertEqual(rank(self.rows, 8, 10), [
            (0x90, 0x60, "jmp", 20, 0), (15, 15, "jmp", 10, 0),
            (0x40, 0x20, "jcc", 10, 90)])

    def test_invalid(self):
        rows = self.rows
        for bad in [rows[:-1], rows[1:-2] + rows[-1:], rows * 2, rows + [rows[1]],
                    rows[:-1] + ["FEX_WINDOW 8 10 4 incomplete"], [rows[1]] + rows]:
            with self.assertRaises(ValueError):
                rank(bad, 8, 10)
        for bad in ["40 20 42 -1 90", "40 20 42 18446744073709551616 0",
                    "40 20 70 1 0", "40 20 20 1 1", "ff 10 10 0 0"]:
            with self.assertRaises(ValueError):
                rank(["FEX_ARMS " + bad, "FEX_WINDOW 8 10 1 complete"], 8, 10)
        with self.assertRaises(ValueError):
            rank(rows, 7, 10)


if __name__ == "__main__":
    unittest.main()
