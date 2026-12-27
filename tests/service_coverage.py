"""Synthetic import, disassembly and historical trace joins."""
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from service_coverage import generate, read_csv


class Coverage(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = p = Path(directory.name)
        (p / "lib.txt").write_text("+1234567890 first\nabcdefghijk second\n")
        (p / "inventory").write_text(
            "slot,symbol,importer,library,nid,dependency\n"
            "16,+1234567890#A#B,eboot.bin,lib,+1234567890,lib.prx\n"
            "24,abcdefghijk#A#B,eboot.bin,lib,abcdefghijk,lib.prx\n")
        (p / "edges").write_text(
            "slot,kind,pc,next,target,interactive,scoped,symbol\n"
            "0x10,import,,,,missing,fallback,+1234567890#A#B\n"
            "0x18,import,,,,offline,primary,abcdefghijk#A#B\n"
            "0x10,thunk,0x20,0x26,0x10,,,\n"
            "0x10,call_thunk,0x80,0x85,0x20,,,\n"
            "0x10,jump_thunk,0x90,0x95,0x20,,,\n")
        self.args = p / "inventory", p / "edges", p, p / "out"

    def test_distinct_evidence(self):
        p = self.root
        (p / "trace").write_text("TRACE_MS abcdefghijk#A#B 55 1 2 3\n")
        (p / "stop").write_text(json.dumps(dict(target="+1234567890#A#B", return_pc=0x85,
                                               service_checkpoint=dict(preceding_submission=17))))
        generate(*self.args, p / "trace", p / "stop")
        missing, offline = read_csv(p / "out/service-trace.csv")
        self.assertEqual((missing["call_sites"], missing["jump_sites"]), ("1", "1"))
        self.assertEqual(missing["nid"], "'+1234567890")
        self.assertEqual((missing["sampled_calls"], missing["stopped_after_frame"]), ("", "17"))
        self.assertEqual((offline["call_sites"], offline["sampled_calls"]), ("0", "55"))
        self.assertEqual(len(read_csv(p / "out/services-to-add.csv")), 1)
        self.assertEqual(len(read_csv(p / "out/implemented-services.csv")), 1)
        call, jump = read_csv(p / "out/service-sites.csv")
        self.assertEqual((call["stopped_after_frame"], jump["stopped_after_frame"]), ("17", ""))

    def test_wrong_image(self):
        edges = self.root / "edges"
        edges.write_text(edges.read_text().replace("#A", "#C"))
        with self.assertRaisesRegex(ValueError, "disagree"):
            generate(*self.args)


if __name__ == "__main__":
    unittest.main()
