import io
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import fex_attribution as profile


class Attribution(unittest.TestCase):
    def test_ranges(self):
        result = profile.attribute(
            ["100\t110\t800\tCheckedAcquire\n", "110\t114\t804\tCheckedGuard\n",
             "108\t110\t900\tBlockEntry\n"],
            {0x100: 2, 0x108: 5, 0x110: 3, 0x114: 1, None: 1})
        self.assertEqual(result["regions"], {"0x800": 2, "0x804": 3})
        self.assertEqual(result["categories"], {"checked-memory": 2, "guard-budget": 3})
        self.assertEqual(result["ambiguous"], 5)
        self.assertEqual(result["unmatched"], 2)
        self.assertEqual(result["total"], 12)
        for bad in ([], ["100\t104\t800\tLoadMem"]):
            with self.assertRaises(ValueError):
                profile.attribute(bad, {})

    def test_leaf_refs_and_pid(self):
        xml = """<node><schema name="time-profile"/>
        <row><thread><process id="p"><pid>7</pid></process></thread><process ref="p"/>
        <tagged-backtrace id="s"><backtrace><frame addr="0x104"/><frame addr="0x108"/>
        </backtrace></tagged-backtrace></row>
        <row><process ref="p"/><tagged-backtrace ref="s"/></row>
        <row><process><pid>8</pid></process><tagged-backtrace ref="s"/></row></node>"""
        self.assertEqual(profile.samples(io.StringIO(xml), 7), {0x104: 2})
        with self.assertRaises(ValueError):
            profile.samples(io.StringIO(xml), 9)

    def test_precise_only(self):
        xml = """<node><schema name="CounterMetricAggregatedForProcess"/>
        <row><process id="p"><pid>7</pid></process><uint64-array>8 9</uint64-array>
        <boolean>0</boolean></row><row><process ref="p"/><uint64-array>1 2</uint64-array>
        <boolean>1</boolean></row></node>"""
        self.assertEqual(profile.counters(io.StringIO(xml), 7),
                         {"intervals": 1, "mean_by_column": [1, 2]})


if __name__ == "__main__":
    unittest.main()
