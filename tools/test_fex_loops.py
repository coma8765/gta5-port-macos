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


def exercise(chain, regions):
    import os
    import subprocess

    def run(start, end, *command):
        env = dict(os.environ, PS5_FEX_TRAIN_EDGES="1", PS5_FEX_PRIMARY="1",
                   PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1", PS5_FEX_COVERAGE="0",
                   PS5_FEX_PROFIT="0", PS5_FEX_AOT_CACHE="", PS5_FEX_PREFIX_POLLS="1",
                   PS5_FEX_LOOP_TOTAL=str(int(start is None)), PS5_FEX_LOOP_AFTER=str(start), PS5_FEX_LOOP_THROUGH=str(end))
        return subprocess.run(command, env=env, stderr=subprocess.PIPE, text=True,
                              check=True, timeout=10).stderr.splitlines()

    totals = rank(run(None, None, chain, "--loop-total"), None, None)
    if (0x190008, 0x190000, "jcc", 78, 2) not in totals:
        raise RuntimeError("incorrect lifetime backedge counts")
    for start in (1, 2):
        lines = run(start, start + 1, chain, "--coverage")
        if rank(lines, start, start + 1) != [(0x190008, 0x190000, "jcc", 39, 1)]:
            raise RuntimeError("incorrect loop delta")
    # The region fixture replaces text between boundaries 5 and 6.
    for start, end in ((1, 5), (6, 7)):
        rank(run(start, end, regions), start, end)
    if "FEX_WINDOW 5 6 0 incomplete" not in run(5, 6, regions):
        raise RuntimeError("window spanning replacement was accepted")


if __name__ == "__main__":
    import sys
    if len(sys.argv) == 3:
        exercise(*sys.argv[1:])
        del sys.argv[1:]
    unittest.main()
