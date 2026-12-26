"""Offline N0 format tests. Run with Python 3.10+ and NumPy."""
from pathlib import Path
import json
import sys
import tempfile
import unittest
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from fex_n0 import decode, load_sites, validate_window


class DiagnosticTest(unittest.TestCase):
    lengths = np.array([4, 5], dtype=np.uint32)

    def test_partial_and_zero(self):
        words = np.array([256+4, 512+3, 256], dtype=np.uint32)
        sites, retired, _, full = decode(words, self.lengths, [10, 20])
        self.assertEqual(sites.tolist(), [0, 1, 0])
        self.assertEqual(retired.tolist(), [4, 3, 0])
        self.assertEqual(full.tolist(), [True, False, False])

    def test_bad_stream(self):
        for words in ([], [1], [256+5], [256+3, 512+2], [256+1024], [256, 256]):
            with self.assertRaises(ValueError):
                decode(np.array(words, dtype=np.uint32), self.lengths, [2])

    def test_replay_window(self):
        with tempfile.TemporaryDirectory() as tmp:
            run = Path(tmp)
            (run / 'inputs.json').write_text(json.dumps(dict(load=7, skip=2, frames=3)))
            rows = [dict(sequence=i) for i in range(9, 12)]
            validate_window(run, rows)
            for bad in (rows[1:], rows[:-1], rows[::-1], [rows[0]] * 3):
                with self.assertRaises(ValueError):
                    validate_window(run, bad)
            (run / 'n0.json').write_text(json.dumps(dict(first=9, last=12)))
            with self.assertRaises(ValueError):
                validate_window(run, rows)

    def test_half_open_owner(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = Path(tmp) / 'sites'
            data.write_text("0\t100\t1\t90\n1\t101\t1\t90\n")
            self.assertEqual([v['function'] for v in load_sites(data, [(100, 101)])], [0, -1])


if __name__ == '__main__':
    unittest.main()
