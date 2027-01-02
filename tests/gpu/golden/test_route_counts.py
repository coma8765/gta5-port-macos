"""Run with python3 -B tests/gpu/golden/test_route_counts.py. No device or captures."""

import unittest

from cases import Case, Variant
from frame_manifest import sha
from route_counts import Observed, RouteCounts, TITLES


def variant(stage):
    return Variant(stage, sha(b"code"), sha(b"module"), "", sha(b"source"), sha(b"layout"))


def frame(name):
    vertex = variant("vertex")
    variants = frozenset((vertex, vertex._replace(bindings=sha(b"other")), variant("fragment")))
    return Case(1, {"frame.ps5s": sha(name), "registration.json": sha(b"registration")},
                4, sha(b"order"), variants,
                dict(width=1, height=1, rgba=sha(b"flip"), targets={"1": sha(b"target")}))


ROW = dict(stage="compute", sha256=sha(b"code"), records="500", metal="passed")


class RouteTests(unittest.TestCase):
    def setUp(self):
        self.report = RouteCounts()

    def test_manifest_expectations_are_not_device_results(self):
        self.report.graphics("PL", frame(b"a"))
        self.report.compute("AW", ROW)
        self.report.compute("AW", ROW)
        summary = self.report.summary()
        self.assertEqual(set(summary), {"PL", "AW", "VS", "GTA"})
        for title in TITLES:
            for kind in ("graphics", "compute"):
                counts = summary[title][kind]
                for field in ("pipelines", "executions", "readbacks", "bypasses"):
                    self.assertIsNone(counts[field])
            self.assertEqual(summary[title]["graphics"]["stages"]["vertex"]["programs"],
                             1 if title == "PL" else None)
            self.assertEqual(summary[title]["compute"]["stages"]["compute"],
                             dict(programs=1 if title == "AW" else None, variants=None))

    def test_same_sequence_shared_pipelines_and_repeated_draws(self):
        for title in TITLES:
            self.report.graphics(title, frame(b"a"), Observed(frozenset(["p"]), 4, 2, 0))
            self.report.graphics(title, frame(b"b"), Observed(frozenset(["p", "q"]), 3, 1, 1))
            self.assertEqual(self.report.summary()[title]["graphics"], dict(
                stages=dict(vertex=dict(programs=1, variants=2),
                            fragment=dict(programs=1, variants=1)),
                pipelines=2, executions=7, readbacks=3, bypasses=1))
            with self.assertRaisesRegex(ValueError, "duplicate"):
                self.report.graphics(title, frame(b"a"))

    def test_control_and_distinct_dispatches(self):
        observed = Observed(frozenset(["pipeline"]), 1, 3, 0)
        self.report.compute("AW", ROW, observed=observed, control=True)
        self.assertIsNone(self.report.summary()["AW"]["compute"]["executions"])
        self.report.compute("AW", ROW)
        for name in (b"a", b"b"):
            self.report.compute("AW", ROW, dispatch=sha(name), variant=variant("compute"),
                                observed=observed)
        self.assertEqual(self.report.summary()["AW"]["compute"], dict(
            stages=dict(compute=dict(programs=1, variants=1)),
            pipelines=1, executions=2, readbacks=6, bypasses=0))
        with self.assertRaisesRegex(ValueError, "duplicate"):
            self.report.compute("AW", ROW, dispatch=sha(b"a"))

    def test_unmatched_inventory_keeps_dispatch_coverage_incomplete(self):
        self.report.compute("PL", ROW, dispatch=sha(b"dispatch"), variant=variant("compute"),
                            observed=Observed(frozenset(["pipeline"]), 1, 1, 0))
        self.report.compute("PL", dict(ROW, sha256=sha(b"other")))
        counts = self.report.summary()["PL"]["compute"]
        self.assertEqual(counts["stages"]["compute"], dict(programs=2, variants=None))
        self.assertIsNone(counts["bypasses"])
        self.assertIsNone(counts["executions"])

    def test_partial_results_keep_known_bypasses_visible(self):
        self.report.graphics("VS", frame(b"a"), Observed(frozenset(), 0, 0, 2))
        self.report.graphics("VS", frame(b"b"), Observed(executions=0))
        counts = self.report.summary()["VS"]["graphics"]
        self.assertEqual(counts["executions"], 0)
        self.assertEqual(counts["minimum_bypasses"], 2)
        for field in ("pipelines", "readbacks", "bypasses"):
            self.assertIsNone(counts[field])

    def test_invalid_evidence(self):
        for evidence in (Observed(executions=True), Observed(executions=5), Observed(bypasses=-1),
                         Observed(readbacks=1), Observed(executions=1, readbacks=3),
                         Observed(pipelines="library")):
            with self.subTest(evidence=evidence), self.assertRaises(ValueError):
                self.report.graphics("GTA", frame(b"a"), evidence)
        with self.assertRaisesRegex(ValueError, "projected"):
            self.report.graphics("GTA", frame(b"a")._replace(readback=None), Observed(executions=1))
        with self.assertRaisesRegex(ValueError, "missing dispatch"):
            self.report.compute("AW", ROW, observed=Observed(executions=1))
        with self.assertRaisesRegex(ValueError, "variant"):
            self.report.compute("AW", ROW, dispatch=sha(b"a"),
                                variant=variant("compute")._replace(rdna=sha(b"wrong")))


if __name__ == "__main__":
    unittest.main()
