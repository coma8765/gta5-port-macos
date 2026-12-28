"""Offline generated archives only. No guest, runner, or performance samples."""
import json
from pathlib import Path
import tempfile
import unittest

from tools import session_report as report
from tools.test_session_bench import LOG, REPORT


def save(path, value):
    path.write_text(json.dumps(value))


def fixture(folder, rev, binary):
    folder.mkdir()
    settings = dict(CMAKE_BUILD_TYPE="Release", PS5_CPU="ON", PS5_FEXCORE="ON",
                    PS5_FEX_CHECKED_IR="ON", PS5_ARM_NATIVE_HEADERS="one;two")
    ctx = dict(boot="a"*64, cpu="cpu", compiler="compiler", os="os", settings=settings,
               inputs=["1"*64, "2"*64], headers=["3"*64, "4"*64], fex="5"*64, unicorn="6"*64,
               args=report.startup.OPTIONS)
    series = dict(revision=rev, binary=binary, context=ctx, warmup=[], summary={})
    for slot in "ab":
        series[slot] = []
        for n in range(3):
            run = folder / f"{slot}-{n}"
            run.mkdir()
            save(run / "stdout", REPORT)
            (run / "stderr").write_text(LOG)
            row = dict(report.startup.score(REPORT, LOG, 0), elapsed_ms=10+n,
                       peers=0, exit_code=0, reason="submission_ready")
            series[slot if n else "warmup"].append(row)
        series["summary"][slot] = report.startup.summary(series[slot])
    save(folder / "results.json", series)
    sample = dict(submitted=900, rendered=12, host_present_ns=[0, 40_000_000, 100_000_000],
                  error=None, gpu_ms=7)
    menu = dict(compatible=True, samples=[sample, sample.copy()], workload="7"*64,
                cache="warm", options=["--fixture"])
    return dict(revision=rev, binary=binary, context=ctx, a=menu, b=None)


class ReportTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.base, self.trial = [Path(folder.name) / key for key in ("base", "trial")]
        self.left = fixture(self.base, report.BASE, "b"*64)
        self.right = fixture(self.trial, "c"*64, "d"*64)

    def audit(self):
        return report.audit(self.base, self.trial)

    def test_first_packet_and_missing_menu_never_supply_fps(self):
        for item in self.audit():
            self.assertEqual(item["candidate"]["median_ms"], 11.5)
            self.assertIsNone(item["delta_presentation_fps"])
        self.left["a"] = dict(compatible=False, samples=[])
        save(self.base / "menu.json", self.left)
        save(self.trial / "menu.json", self.right)
        item = self.audit()[0]
        self.assertIsNone(item["delta_presentation_fps"])
        self.assertTrue(item["candidate_menu"]["compatible"])

    def test_only_host_intervals_supply_rate(self):
        for row in self.right["a"]["samples"]:
            row.update(host_present_ns=[5, 25_000_005], gpu_ms=None)
        save(self.base / "menu.json", self.left)
        save(self.trial / "menu.json", self.right)
        item = self.audit()[0]
        self.assertEqual(item["baseline_menu"]["presentation_fps"]["median"], 20)
        self.assertEqual(item["baseline_menu"]["gpu_ms"]["median"], 7)
        self.assertIsNone(item["candidate_menu"]["gpu_ms"])
        self.assertEqual(item["candidate_menu"]["counts"][0],
                         dict(submitted=900, rendered=12, presented=2))
        self.assertEqual(item["delta_presentation_fps"], 20)

    def test_reject_unmatched_archives(self):
        path = self.base / "results.json"
        original = path.read_text()
        for keys, value in [(("revision",), "e"*64), (("binary",), "d"*64),
                            (("context","cpu"), "other"), (("context","inputs"), ["2"*64,"1"*64]),
                            (("context","settings","CMAKE_BUILD_TYPE"), "Debug"),
                            (("context","settings","PS5_FEX_CHECKED_IR"), "OFF"),
                            (("context","args"), []), (("a",1,"entries"), 21),
                            (("b",0,"presented_frames"), 1), (("a",0,"exit_code"), False)]:
            data = json.loads(original)
            parent = data
            for key in keys[:-1]:
                parent = parent[key]
            parent[keys[-1]] = value
            save(path, data)
            with self.subTest(keys=keys), self.assertRaises(ValueError):
                self.audit()

    def test_matching_but_inadequate_evidence(self):
        for folder in (self.base, self.trial):
            path = folder / "results.json"
            series = report.load(path)
            series["context"]["inputs"] = ["1"*64]*2
            save(path, series)
        with self.assertRaisesRegex(ValueError, "workload"):
            self.audit()

    def test_require_archived_warm_cache(self):
        for bad in (LOG.replace("hit", "miss"), LOG + '"qualification_cache": "miss"'):
            (self.trial / "b-2" / "stderr").write_text(bad)
            with self.assertRaises(ValueError):
                self.audit()

    def test_reject_menu_mismatch_and_counter_proxies(self):
        save(self.base / "menu.json", self.left)
        for key, value in [("cache", "cold"), ("options", []), ("workload", "8"*64),
                           ("host_present_ns", []), ("host_present_ns", [1,1]),
                           ("host_present_ns", [4,3]), ("rendered", 2), ("submitted", True),
                           ("presentation_fps", 900), ("error", "timeout"), ("gpu_ms", -1)]:
            data = json.loads(json.dumps(self.right))
            menu = data["a"]
            (menu if key in menu else menu["samples"][0])[key] = value
            save(self.trial / "menu.json", data)
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.audit()
