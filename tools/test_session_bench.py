"""Synthetic common-session benchmark checks. No game inputs required."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tools.session_bench import BASE_MODES, bench, compare, full_revision, measure, score, summary, validate_series


REPORT = dict(executed=True, reason="submission_ready", graphics_submission="graphics",
              command_words=48, worker_create_errors=0, retired_submissions=0,
              retired_dma=0, indexed_flips=0, chain_flips=0, frames=0)
NATIVE = "ARM_NATIVE 0 120 20 500 65 8 0 345 9000\n"
CACHE = '{\n  "qualification_cache": "hit"\n}\n'
LOG = CACHE + "CPU_BACKEND native-arm64\nARM_STATIC_OWNER admitted=1\n" + NATIVE
HISTORICAL = CACHE + "CPU_BACKEND fexcore\n" + NATIVE


class SessionBenchTests(unittest.TestCase):
    def test_full_revision(self):
        for n in (40, 64):
            self.assertTrue(full_revision("f" * n))
        for value in (None, "x" * 40, "a" * 8, "a" * 39, "a" * 41, "a" * 63, "a" * 65):
            self.assertFalse(full_revision(value))
            with self.assertRaisesRegex(ValueError, "full revision"):
                validate_series(dict(revision=value))

    def test_first_packet_with_native_and_fex_work(self):
        row = score(REPORT, LOG, 0)
        self.assertEqual((row["command_words"], row["entries"], row["blocks"], row["fex_retired"]),
                         (48, 20, 65, 345))
        self.assertEqual((row["observed_packets"], row["retired_submissions"],
                          row["rendered_frames"], row["presented_frames"]), (1, 0, 0, 0))
        self.assertIsNone(row["gpu_ms"])
        self.assertIsNone(row["presentation_fps"])

    def test_requires_clean_first_graphics_boundary(self):
        with self.assertRaises(ValueError):
            score(REPORT, LOG, 1)
        for field, value in dict(executed=False, reason="deadline", graphics_submission="compute",
                                 command_words=0, worker_create_errors=1, retired_submissions=1,
                                 retired_dma=1, indexed_flips=1, chain_flips=1, frames=1).items():
            with self.subTest(field=field), self.assertRaises(ValueError):
                score(dict(REPORT, **{field: value}), LOG, 0)
        for field in REPORT:
            with self.subTest(missing=field), self.assertRaises(ValueError):
                score({k: v for k, v in REPORT.items() if k != field}, LOG, 0)
        with self.assertRaises(ValueError):
            score(dict(REPORT, frames=False), LOG, 0)

    def test_requires_warm_cache_and_unambiguous_native_evidence(self):
        for log in (LOG.replace("hit", "miss"), LOG.replace("native-arm64", "unicorn"),
                    LOG.replace("native-arm64", "fexcore"), HISTORICAL, LOG.replace("admitted=1", "admitted=0"),
                    LOG.replace(NATIVE, ""), LOG + NATIVE, LOG.replace("ARM_NATIVE 0", "ARM_NATIVE 1"),
                    LOG.replace("20 500", "0 500"), LOG.replace("65 8", "0 8"),
                    LOG.replace("8 0 345", "0 0 345"), LOG.replace("8 0 345", "8 1 345")):
            with self.subTest(log=log), self.assertRaises(ValueError):
                score(REPORT, log, 0)

    def test_pinned_archives_need_final_native_execution(self):
        with self.assertRaises(ValueError):
            score(REPORT, HISTORICAL, 0, archived_baseline="a"*64)
        for pin in BASE_MODES:
            self.assertEqual(score(REPORT, HISTORICAL, 0, archived_baseline=pin), score(REPORT, LOG, 0))
            for bad in (HISTORICAL.replace("fexcore", "unicorn"), HISTORICAL + "CPU_BACKEND fexcore\n",
                        HISTORICAL.replace(NATIVE, ""), HISTORICAL + NATIVE,
                        HISTORICAL.replace("20 500", "20 0"), HISTORICAL.replace("8 0 345", "8 1 345")):
                with self.subTest(pin=pin, log=bad), self.assertRaises(ValueError):
                    score(REPORT, bad, 0, archived_baseline=pin)

    def test_only_warmup_can_miss_cache(self):
        cold = LOG.replace("hit", "miss")
        self.assertEqual(score(REPORT, cold, 0, warmup=True)["entries"], 20)
        with self.assertRaises(ValueError):
            score(REPORT, cold, 1, warmup=True)

    def test_compare_matches_each_input_and_requires_completed_runs(self):
        row = dict(score(REPORT, LOG, 0), exit_code=0, peers=0, reason="submission_ready")
        rows = [dict(row, elapsed_ms=t) for t in (10, 20)]
        native = dict(mode="owner-v2", graph="1"*64, generator="2"*64, emitter="3"*64,
                      registry="4"*64, programs=["5"*64], recipe=None)
        ctx = dict(cpu="same", generated=native, headers=["6"*64], settings={"PS5_ARM_NATIVE_HEADERS":"one"})
        base = dict(context=ctx, a=rows, b=rows, revision="a" * 64, warmup=rows,
                    summary={k: summary(rows) for k in "ab"})
        new = dict(base, revision="b" * 40, b=[dict(r, elapsed_ms=12) for r in rows])
        new["summary"] = {k: summary(new[k]) for k in "ab"}
        self.assertEqual([r["delta_ms"] for r in compare(base, new)], [0, -3])
        for bad in (base, dict(new, context=dict(ctx, cpu="other")), dict(new, b=rows * 2),
                    dict(new, warmup=[]), dict(new, a=[dict(r, presentation_fps=1) for r in rows]), dict(new, a=[dict(r, peers=1) for r in rows]),
                    dict(new, a=[dict(r, command_words=24) for r in rows])):
            with self.subTest(trial=bad), self.assertRaises(ValueError):
                compare(base, bad)
        del base["summary"]
        with self.assertRaises(ValueError):
            compare(base, new)

    def test_measure_excludes_overlapping_runner(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            runner = root / "fixture"
            runner.write_text("#!/bin/sh\nsleep 0.05\necho '" + json.dumps(REPORT) +
                              "'\necho '" + LOG + "' >&2\n")
            runner.chmod(0o700)
            with patch.object(bench, "preflight"), patch.object(bench, "output", return_value=""), \
                    (root / "lock").open("wb") as lease:
                for peers in (0, 1):
                    with patch.object(bench, "sample_load", return_value={"other_runners": peers}):
                        row = measure(runner, root, root / str(peers), lease, warmup=False)
                    self.assertEqual(row["peers"], peers)
                    self.assertEqual("error" in row, bool(peers))
                    self.assertGreater(row["elapsed_ms"], 0)

    def test_summary_of_matched_samples(self):
        rows = [dict(command_words=48, elapsed_ms=ms) for ms in (12, 70, 10)]
        result = summary(rows)
        self.assertEqual((result["min_ms"], result["median_ms"], result["max_ms"]), (10, 12, 70))
        self.assertEqual(summary(rows[:2])["median_ms"], 41)
        for bad in ([], rows[:1], rows + [dict(rows[0], command_words=24)],
                    rows + [dict(rows[0], error="timeout")]):
            with self.subTest(rows=bad), self.assertRaises(ValueError):
                summary(bad)


if __name__ == "__main__":
    unittest.main()
