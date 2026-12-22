"""Synthetic inputs only. No dependency on private images, Xcode or Capstone."""
from collections import Counter
from io import StringIO
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import fex_block_profile as profile


class BlockProfile(unittest.TestCase):
    @patch.object(profile, "disassemble", lambda pc, data: [(pc, "nop"), (pc+4, "nop")])
    def test_interior_leaf(self):
        stream = StringIO("fex-block-v2\t7\nregion\t1000\ta0\t1\n"
                          "10\t1\tCheckedTLB\t1f2003d51f2003d5\n")
        profile.line(stream)
        ns = Counter({0x1011: 2000000, 0x1013: 1000000, 0x1014: 4000000, 0x1018: 1000000})
        r = profile.rank(stream, ns, Counter(ns.keys()), 1, 1)
        self.assertEqual([x["sampled_ms_frame"] for x in r["hot"][0]["arm64"]], [3, 4])
        self.assertEqual(r["excluded_ms_frame"], {"unmapped": 1})

    @patch.object(profile, "disassemble", lambda pc, data: [(pc, "nop")])
    def test_recycled_address_and_weight(self):
        stream = StringIO("fex-block-v2\t7\nregion\t1000\ta0\t2\n"
                          "10\t1\tCheckedTLB\t1f2003d5\n14\t2\tCheckedGuard\t1f2003d5\n"
                          "region\t1000\tb0\t1\n14\t1\tBlockEntry\t1f2003d5\n")
        profile.line(stream)
        ns = Counter({0x1010: 3000000, 0x1014: 2000000, None: 1000000})
        r = profile.rank(stream, ns, Counter({0x1010: 2, 0x1014: 1, None: 1}), 2, 5)
        self.assertEqual(r["category_ms_frame"], {"checked-memory": 1.5})
        self.assertEqual(r["excluded_ms_frame"], {"ambiguous": 1, "unmapped": 0.5})
        self.assertEqual(r["hot"][0]["samples"], 2)
        self.assertEqual(r["hot"][0]["arm64"][0]["pc"], "0x1010")

    @patch.object(profile, "disassemble", lambda pc, data: [(pc, "nop")])
    def test_same_entry_recompiled_at_same_base(self):
        stream = StringIO("fex-block-v2\t7\nregion\t1000\ta0\t1\n"
                          "10\t1\tBlockEntry\t1f2003d5\n"
                          "region\t1000\ta0\t2\n10\t1\tBlockEntry\t1f2003d5\n"
                          "14\t1\tCheckedTLB\t1f2003d5\n")
        profile.line(stream)
        ns = Counter({0x1010: 1000000, 0x1015: 2000000})
        r = profile.rank(stream, ns, Counter(ns.keys()), 1, 2)
        self.assertEqual(r["excluded_ms_frame"], {"ambiguous": 1})
        self.assertEqual(r["hot"][0]["publication"], 2)
        self.assertEqual([x["sampled_ms_frame"] for x in r["hot"][0]["arm64"]], [0, 2])

    def test_incomplete(self):
        for data in ("", "0\t1\tA\t00\n", "0\t1\tA\t12345678"):
            with self.assertRaises(ValueError):
                list(profile.regions(StringIO("region\t1000\ta0\t1\n" + data)))

    def test_window(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "trace.xml"
            path.write_text('<node><schema name="time-profile"/>' + ''.join(
                f'<row><sample-time>{t}</sample-time><process><pid>2</pid></process>'
                f'<thread><tid>{tid}</tid></thread><thread-state>Running</thread-state>'
                '<weight>42</weight><tagged-backtrace><backtrace><frame addr="0xc"/>'
                '</backtrace></tagged-backtrace></row>'
                for t, tid in [(1, 7), (2, 7), (3, 8), (4, 7)]) + '</node>')
            self.assertEqual(profile.sample_weights(path, 2, 7, 2, 4), ({12: 42}, {12: 1}))

    def test_frames(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "run.log"
            text = "".join(f"FEX_FRAME {i} " + "0 " * 16 + f"{i*30000000}\n" for i in (1, 2))
            text += ('RT_FRAME {"sequence":2,"origin":"live","status":"gpu_completed",'
                     '"frame_lag":0,"output_reused":false,"cross_frame":false}\n')
            path.write_text(text)
            self.assertEqual(profile.gameplay(path, 2, 2)["fex_elapsed_mean_ms"], 30)
            path.write_text(text.replace('"frame_lag":0', '"frame_lag":1'))
            with self.assertRaises(ValueError):
                profile.gameplay(path, 2, 2)


if __name__ == "__main__":
    unittest.main()
