"""Generated launch and worker logs. No game files, compiler or GPU required."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from shader_report import main, summary


MISS = "RT_SHADER_LOOKUP 1 prepared=0 memory=1 restored=0 missing=3 lookup_us=11 restore_us=5"
QUEUE = "RT_SHADER_QUEUE 1 new=2 joined=1 us=35"
PROJECT = "RT_SHADER_EXPORT 1 projected=1 us=1500 ok=1"
IMPORT = "RT_SHADER_IMPORT 1 projected=1 us=65 ok=1"
PREP = "RT_SHADER_PREP 1 exported=2 total=4 us=1800 queue_us=35 export_us=1500 import_us=65 dedup=1 projected=1"
DRAW = "RT_SHADER_FRAME 1 draws=4 wait_us=17 blocked=1"
END = "RT_SHADER_END"
WINDOW = ("WINDOW fps=31.60 encode_wait_p95_us=210 frames=5 shown=2 completed=3 "
          "dropped=1 failed=1 enqueue_us=3.00")


class ShaderReportTests(unittest.TestCase):
    def test_indexed_translation_counts_are_separate_from_rendered_draws(self):
        summary_row = summary(["INDEXED_TRANSLATIONS hits=0 misses=2",
                               "INDEXED_TRANSLATIONS hits=1 misses=1", END])
        self.assertEqual(summary_row["indexed_translations"], dict(jobs=2, hits=1, misses=3))
        self.assertIsNone(summary_row["lookups"])
        self.assertTrue(summary_row["before_first_draw"])
        self.assertIsNone(summary([DRAW, END])["indexed_translations"])
        for reason in ("invalid_scoped_image_input", "unverified_indexed_color_load", "other_private"):
            stop = json.dumps(dict(executed=True, reason=reason, graphics_submission="graphics",
                                   indexed_flips=1))
            report = summary(["INDEXED_TRANSLATIONS hits=1 misses=1", stop, END])
            self.assertEqual(report["session_stop"], "redacted" if reason == "other_private" else reason)
            self.assertIsNone(report["lookups"])
        for invalid in ("hits=1", "hits=1 hits=2 misses=1", "hits=1 misses=2 reason=private"):
            with self.assertRaises(ValueError):
                summary(["INDEXED_TRANSLATIONS " + invalid])

    def test_window_drop_causes_are_complete_or_absent(self):
        counts = ("dropped_closed=1 dropped_backpressure=2 dropped_occluded=3 "
                  "dropped_no_drawable=4")
        row = "WINDOW fps=0.00 frames=10 shown=0 completed=0 dropped=10 failed=0"
        self.assertNotIn("dropped_closed", summary([row])["presentation"])
        current = summary([row + " " + counts + " dropped_private=/private"])["presentation"]
        self.assertEqual(current["dropped_occluded"], 3)
        self.assertEqual(current["dropped_no_drawable"], 4)
        self.assertNotIn("dropped_private", current)
        for invalid in ("dropped_closed=10", counts.replace("=4", "=5"), counts + " dropped_closed=1"):
            with self.assertRaises(ValueError):
                summary([row + " " + invalid])

    def test_drained_window_accounts_for_every_submission(self):
        causes = " dropped_occluded=0 dropped_closed=0 dropped_backpressure=0 dropped_no_drawable=0"
        row = "WINDOW fps=0.00 frames=2 shown=0 completed=1 dropped=0 failed=0"
        self.assertEqual(summary([row])["presentation"]["submitted"], 2)  # Legacy total only.
        for invalid in (row, row.replace("shown=0", "shown=1"), row.replace("completed=1", "completed=3")):
            with self.subTest(row=invalid), self.assertRaises(ValueError):
                summary([DRAW, END, invalid + causes])

        empty = "WINDOW fps=0.00 frames=0 shown=0 completed=0 dropped=0 failed=0"
        self.assertEqual(summary([empty + causes])["presentation"]["submitted"], 0)
        mixed = WINDOW + causes.replace("dropped_occluded=0", "dropped_occluded=1")
        report = summary([DRAW, END, mixed])
        self.assertEqual(report["presentation"]["submitted"], 5)
        self.assertEqual((report["status"], report["frames"], report["completed_draws"]), ("observed", 1, 4))

    def test_window_evidence_is_separate_from_shader_completion(self):
        session = json.dumps(dict(executed=True, reason="cancelled", graphics_submission="graphics"))
        report = summary([DRAW, "WINDOW first_presented=1\n", session, END, WINDOW + " path=/private"])
        self.assertEqual(report["presentation"], dict(first_presented=True, submitted=5, shown=2,
                                                       completed=3, dropped=1, failed=1))
        self.assertEqual((report["status"], report["frames"], report["session_stop"]),
                         ("observed", 1, "cancelled"))
        self.assertNotIn("private", json.dumps(report))
        failed = summary(["RT_SHADER_FAILURE 1 stage=import reason=missing_range", END, WINDOW])
        self.assertEqual(failed["first_failure"]["stage"], "import")
        self.assertIsNone(failed["presentation"]["first_presented"])

    def test_window_records_can_be_absent_or_partial(self):
        self.assertIsNone(summary([DRAW, END])["presentation"])
        for marker in ("0", "10", "1 /private"):
            self.assertIsNone(summary(["WINDOW first_presented=" + marker])["presentation"])
        marker = summary(["WINDOW first_presented=1"])["presentation"]
        self.assertIs(marker["first_presented"], True)
        self.assertIsNone(marker["shown"])
        self.assertIsNone(marker["submitted"])
        hidden = summary(["WINDOW fps=0.00 frames=1 shown=0 completed=0 dropped=1 failed=0"])
        self.assertEqual(hidden["presentation"], dict(first_presented=None, submitted=1, shown=0,
                                                       completed=0, dropped=1, failed=0))

    def test_late_presentation_preserves_snapshot_and_renderer_in_either_order(self):
        marker = "WINDOW first_presented=1"
        snapshot = "WINDOW fps=0.00 frames=1 shown=0 completed=1 dropped=0 failed=0"
        expected = summary([DRAW, END])
        expected["presentation"] = dict(first_presented=True, submitted=1, shown=0,
                                        completed=1, dropped=0, failed=0)
        for rows in ((marker, snapshot), (snapshot, marker)):
            with self.subTest(rows=rows):
                self.assertEqual(summary([DRAW, END, *rows]), expected)

    def test_reject_duplicate_marker_or_marker_with_zero_completions(self):
        marker = "WINDOW first_presented=1"
        dropped = "WINDOW fps=0.00 frames=1 shown=0 completed=0 dropped=1 failed=0"
        for rows in ((marker, dropped), (dropped, marker), (marker, marker), (marker, WINDOW, marker)):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                summary([DRAW, END, *rows])

    def test_fresh_request_join_and_cache_hits(self):
        report = summary([
            MISS, QUEUE, PROJECT, IMPORT, PREP, "RT_SHADER_WAIT 1 us=17",
            "RT_SHADER_PIPELINE 1 draw=0 us=13 ok=1", DRAW,
            'RT_FRAME {"sequence":1,"status":"gpu_completed","shader_wait_us":17}',
            "RT_SHADER_LOOKUP 2 prepared=1 memory=2 restored=3 missing=0 lookup_us=9",
            "RT_SHADER_FRAME 2 draws=6 wait_us=0 blocked=0",
            "RT_SHADER_STATS frames=2 hits=7 unique=2 dedup=1 completed=2 failed=0 wait_us=17", END,
        ])
        self.assertEqual(report["status"], "observed")
        self.assertEqual(report["lookups"], dict(prepared=1, memory=3, restored=3, missing=3))
        self.assertEqual(report["jobs"], dict(new=2, joined=1, completed=2, failed=0))
        self.assertEqual(report["exports"], dict(projected=1, full=0))
        self.assertEqual((report["frames"], report["completed_draws"]), (2, 10))
        self.assertEqual((report["wait_free_frames"], report["blocked_pct"]), (1, 50))
        times = report["timings_us"]
        self.assertEqual(times["frame_wait"], dict(count=2, median=8.5, p95=17, maximum=17))
        for phase, value in (("queue", 35), ("restore", 5), ("prepare", 1800), ("import", 65),
                             ("pipeline", 13), ("handoff", 1500), ("draw_wait", 17)):
            self.assertEqual(times[phase], dict(count=1, median=value, p95=value, maximum=value))
        self.assertIsNone(times["compile"])

    def test_projection_recovers_only_with_full_import_and_draw(self):
        rows = [MISS, QUEUE, PROJECT, "RT_SHADER_IMPORT 1 projected=1 us=43 ok=0",
                "RT_PROJECT_FALLBACK 1 private details /path/0x1234",
                "RT_SHADER_EXPORT 1 projected=0 us=800 ok=1",
                "RT_SHADER_IMPORT 1 projected=0 us=74 ok=1"]
        self.assertEqual(summary(rows)["recovered"], 0)
        report = summary(rows + [DRAW, END])
        self.assertEqual(report["exports"], dict(projected=1, full=1))
        self.assertEqual((report["fallbacks"], report["recovered"], report["import_failures"]), (1, 1, 1))
        self.assertIsNone(report["first_failure"])
        self.assertNotIn("private", json.dumps(report))
        self.assertEqual(summary(rows[:-1] + [DRAW, END])["recovered"], 0)

    def test_preload_and_worker_are_not_frame_waits(self):
        report = summary([
            "RT_SHADER_WARMUP scanned=9 indexed=7 packs=1 ready=2 skipped=0 scan_us=30 import_us=70 elapsed_us=120",
            "RT_SHADER_STARTUP published=2 join_us=8",
            "RT_EXPORT_WORKER sequence=1 projected=1 reused=0 spawn_us=42 request_us=100 ok=1",
            "RT_EXPORT_WORKER sequence=2 projected=0 reused=1 spawn_us=0 request_us=50 ok=1",
            "RT_SHADER_FRAME 1 draws=2 wait_us=0 blocked=0", END])
        times = report["timings_us"]
        self.assertEqual(times["worker_spawn"]["count"], 1)
        self.assertEqual(times["worker_request"]["median"], 75)
        self.assertEqual(times["startup_join"]["maximum"], 8)
        self.assertEqual(times["preload_import"]["maximum"], 70)
        self.assertIsNone(times["restore"])
        self.assertEqual(report["wait_free_pct"], 100)
        timed = summary(["RT_EXPORT_STARTUP setup_us=700 spawn_us=10",
                         "RT_EXPORT_WORKER sequence=1 projected=1 reused=0 setup_wait_us=15 request_us=60 ok=0",
                         "RT_SHADER_FAILURE 1 stage=export reason=realtime_export_refused"])
        self.assertEqual(timed["timings_us"]["worker_setup"]["maximum"], 700)
        self.assertEqual(timed["timings_us"]["setup_wait"]["median"], 15)
        self.assertEqual(timed["first_failure"]["reason"], "realtime_export_refused")

    def test_automatic_session_stop_before_renderer(self):
        session = json.dumps(dict(executed=False, graphics_submission="not_reached",
                                  reason="backend_unqualified", frames=17, nid="private"))
        report = summary([session])
        self.assertEqual(report["status"], "stopped_before_draw")
        self.assertEqual(report["session_stop"], "backend_unqualified")
        self.assertIsNone(report["completed_draws"])
        self.assertNotIn("private", json.dumps(report))
        self.assertEqual(summary([DRAW, session])["status"], "truncated")

    def test_startup_stops_and_indexed_flips_are_separate_from_shader_draws(self):
        for reason in ("ambiguous_dependency", "scoped_mapping_overlap"):
            session = json.dumps(dict(executed=False, graphics_submission="not_reached",
                                      reason=reason, indexed_flips=0))
            report = summary([session])
            self.assertEqual((report["status"], report["session_stop"]), ("stopped_before_draw", reason))
            self.assertEqual(report["indexed_flips"], 0)
            self.assertIsNone(report["first_failure"])
        # The final submission can be a release after earlier indexed work.
        indexed = dict(executed=True, graphics_submission="release_only", reason="deadline", indexed_flips=7)
        report = summary([json.dumps(indexed), END])
        self.assertEqual(report["indexed_flips"], 7)
        self.assertEqual(report["status"], "indexed_only")
        self.assertFalse(report["before_first_draw"])
        self.assertIsNone(report["completed_draws"])
        self.assertIsNone(report["first_draw_sequence"])
        self.assertEqual(summary([MISS, json.dumps(indexed), END])["status"], "truncated")
        self.assertEqual(summary([DRAW, json.dumps(indexed), END])["status"], "observed")
        with self.assertRaises(ValueError):
            summary([json.dumps(dict(indexed, executed=False))])
        self.assertIsNone(summary([DRAW, END])["indexed_flips"])
        for count in (-1, 1 << 64, True, "private"):
            with self.assertRaises(ValueError):
                summary([json.dumps(dict(indexed, indexed_flips=count))])
        with self.assertRaises(ValueError):
            summary([session, json.dumps(indexed)])

    def test_window_startup_deadline_precedes_shader_work(self):
        session = json.dumps(dict(executed=True, graphics_submission="not_reached", reason="deadline"))
        report = summary(["RT_SHADER_STATS unique=0 dedup=0 completed=0 failed=0", END, session,
                          "WINDOW fps=0.00 frames=0 shown=0 completed=0 dropped=0 failed=0"])
        self.assertEqual((report["status"], report["session_stop"]), ("stopped_before_draw", "deadline"))
        self.assertIsNone(report["first_failure"])
        self.assertIsNone(report["lookups"])
        self.assertEqual(report["presentation"]["submitted"], 0)
        self.assertIsNone(report["presentation"]["first_presented"])

    def test_cancelled_final_publication_keeps_only_completed_draws(self):
        lookup = "RT_SHADER_LOOKUP 3 prepared=0 memory=0 restored=2 missing=0 lookup_us=9"
        cancel = "RT_SHADER_FAILURE 3 stage=publish reason=cancelled"
        session = json.dumps(dict(executed=True, reason="cancelled", graphics_submission="graphics"))
        stats = "RT_SHADER_STATS frames=2 unique=0 dedup=0 completed=0 failed=0"
        report = summary([DRAW, lookup, cancel, session, stats, END])
        self.assertEqual((report["status"], report["session_stop"]), ("observed", "cancelled"))
        self.assertEqual(report["cancelled_publication"], 3)
        self.assertIsNone(report["first_failure"])
        self.assertEqual(report["lookups"]["restored"], 2)
        self.assertEqual((report["frames"], report["completed_draws"]), (1, 4))
        fallback = ["RT_SHADER_EXPORT 1 projected=1 us=3 ok=0", "RT_PROJECT_FALLBACK 1 private",
                    "RT_SHADER_EXPORT 1 projected=0 us=4 ok=1", "RT_SHADER_IMPORT 1 projected=0 us=2 ok=1"]
        recovered = summary([*fallback, DRAW, lookup, cancel, session, stats, END])
        self.assertEqual((recovered["recovered"], recovered["cancelled_publication"]), (1, 3))

        failure = "RT_SHADER_FAILURE 3 stage=publish reason=scoped_write_failed"
        failed_jobs = "RT_SHADER_STATS frames=2 unique=1 dedup=0 completed=0 failed=1"
        other = lookup.replace("LOOKUP 3", "LOOKUP 2")
        for rows in (
            [lookup, cancel, stats, END],
            [lookup, cancel, session.replace("true", "false"), stats, END],
            [lookup, cancel, session.replace("cancelled", "deadline"), stats, END],
            [lookup, cancel, session.replace('"graphics"', '"not_reached"'), stats, END],
            [lookup, cancel, json.dumps(dict(json.loads(session), source_unchanged=False)), stats, END],
            [lookup, cancel, session, failed_jobs, END],
            [lookup, cancel, session, stats.replace("frames=2", "frames=1"), END],
            [lookup, "RT_SHADER_PIPELINE 3 draw=1 us=2 ok=0", cancel, session, stats, END],
            [lookup, "RT_SHADER_IMPORT 3 projected=0 us=2 ok=0", cancel, session, stats, END],
            [lookup, "RT_SHADER_EXPORT 3 projected=0 us=2 ok=0", cancel, session, stats, END],
            [lookup, cancel, "RT_EXPORT_WORKER sequence=5 projected=0 reused=1 request_us=3 ok=0", session, stats, END],
            [lookup, cancel, "RT_SHADER_READY 5", session, stats, END],
            [session, lookup, cancel, stats, END],
            [lookup, cancel, session, stats],
            [lookup, cancel, session, END],
            [cancel, session, stats, END],
            [other, cancel, session, stats, END],
            [other, lookup, cancel, session, stats, END],
            [lookup, DRAW.replace("FRAME 1", "FRAME 3"), cancel, session, stats, END],
            [lookup, cancel, DRAW.replace("FRAME 1", "FRAME 5"), session, stats, END],
            [lookup, failure, session, stats, END],
            [lookup, cancel, cancel, session, stats, END],
            [lookup, failure, cancel, session, stats, END],
            [lookup, cancel, failure, session, stats, END],
            [lookup, cancel.replace("publish", "bind"), session, stats, END],
            [lookup, cancel + " draw=0", session, stats, END],
        ):
            with self.subTest(rows=rows):
                report = summary([DRAW, *rows])
                self.assertEqual(report["status"], "failed")
                self.assertIsNotNone(report["first_failure"])
                self.assertIsNone(report["cancelled_publication"])

    def test_compiler_refusal_and_pipeline_failure(self):
        report = summary([MISS, QUEUE, "RT_SHADER_EXPORT 1 projected=0 us=701 ok=0",
                          "RT_SHADER_FAILURE 1 stage=export reason=realtime_export_failed draw=1",
                          "RT_SHADER_WAIT 1 us=42", "RT_SHADER_FAILURE 1 stage=bind reason=cancelled"])
        self.assertEqual(report["status"], "failed")
        self.assertTrue(report["before_first_draw"])
        self.assertEqual(report["first_failure"], dict(sequence=1, draw=1, stage="export",
                                                       reason="realtime_export_failed"))
        self.assertEqual(report["export_failures"], 1)
        self.assertEqual(report["jobs"], dict(new=2, joined=1, completed=None, failed=None))
        self.assertEqual(report["timings_us"]["draw_wait"]["maximum"], 42)
        self.assertIsNone(report["timings_us"]["frame_wait"])
        self.assertIsNone(report["wait_free_pct"])
        failed = summary([DRAW, "RT_SHADER_PIPELINE 2 draw=3 us=9 ok=0",
                          "RT_SHADER_FAILURE 2 stage=pipeline reason=compiled_metal_pipeline_failed draw=3", END])
        self.assertEqual(failed["status"], "failed")
        self.assertFalse(failed["before_first_draw"])
        self.assertEqual((failed["pipeline_failures"], failed["completed_draws"]), (1, 4))
        self.assertEqual(failed["first_failure"]["sequence"], 2)

    def test_automatic_tool_failure_only_on_required_miss(self):
        for reason in ("missing_shader_tool_first_draw", "untrusted_shader_tool_spirv-val",
                       "invalid_shader_tool_metal_bin", "missing_shader_tool_private"):
            notice = f"RT_SHADER_COMPILER reason={reason}"
            self.assertIsNone(summary([notice, DRAW, END])["first_failure"])
            report = summary([notice, MISS, f"RT_SHADER_FAILURE 1 stage=queue reason={reason} draw=1", END])
            expected = "redacted" if reason.endswith("_private") else reason
            self.assertEqual(report["first_failure"]["reason"], expected)

    def test_setup_and_replay_failures_before_first_completed_draw(self):
        setup = summary(["RT_SHADER_FAILURE 0 stage=setup reason=realtime_shader_index_entry_limit"])
        self.assertEqual(setup["status"], "failed")
        self.assertEqual(setup["first_failure"], dict(sequence=0, draw=None, stage="setup",
                                                     reason="realtime_shader_index_entry_limit"))
        replay = summary(["RT_SHADER_LOOKUP 1 prepared=3 memory=0 restored=0 missing=0 lookup_us=7",
                          "RT_SHADER_FAILURE 1 stage=replay reason=missing_linear_sampled_backing draw=1", END])
        self.assertEqual(replay["lookups"]["prepared"], 3)
        self.assertEqual(replay["first_failure"]["reason"], "missing_linear_sampled_backing")
        self.assertTrue(replay["before_first_draw"])
        self.assertIsNone(replay["completed_draws"])

    def test_truncation_missing_measurements_and_redaction(self):
        for rows in ([], [MISS, QUEUE], ['RT_FRAME {"status":"gpu_completed"}'], ['{"live_index":true}']):
            report = summary(rows)
            self.assertEqual(report["status"], "truncated")
            self.assertIsNone(report["completed_draws"])
            self.assertTrue(report["before_first_draw"])
            self.assertIsNone(report["timings_us"]["draw_wait"])
        self.assertEqual(summary([DRAW])["status"], "truncated")
        partial = summary([DRAW, "RT_SHADER_QUEUE 2 new=1 joined=0 us=7", END])
        self.assertEqual(partial["status"], "truncated")
        self.assertEqual(partial["completed_draws"], 4)
        self.assertEqual(summary(["RT_SHADER_FRAME 1 draws=0 wait_us=0 blocked=0", END])["status"],
                         "stopped_before_draw")
        private = summary(["RT_SHADER_FAILURE 2 stage=/private reason=guest_address_123", END])
        self.assertEqual(private["first_failure"], dict(sequence=2, draw=None, stage="other", reason="redacted"))

    def test_sub_microsecond_blocks_and_nearest_rank(self):
        rows = [f"RT_SHADER_FRAME {i+1} draws=1 wait_us={i} blocked=1" for i in range(20)]
        report = summary(rows + [END])
        self.assertEqual(report["wait_free_pct"], 0)
        self.assertEqual(report["timings_us"]["frame_wait"], dict(count=20, median=9.5, p95=18, maximum=19))

    def test_cli_and_matching_request_directories(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            for subdir, elapsed in (("projected/1", 1400), ("1", 99), ("projected/2", 78)):
                frame = root / subdir
                frame.mkdir(parents=True)
                (frame / "shader-export.log").write_text(
                    "private traceback\nRT_SHADER_TIMING guest_export_us=250\nRT_SHADER_TIMING compile_us=910\n"
                    f"RT_EXPORT_HANDOFF pid=777 elapsed_us={elapsed}\n")
            (root / "cold").write_text("\n".join([MISS, QUEUE, PROJECT, IMPORT, DRAW, END, ""]))
            (root / "warm").write_text("RT_SHADER_FRAME 2 draws=5 wait_us=1")
            (root / "control").write_text(
                "RT_SHADER_LOOKUP 1 prepared=2 memory=0 restored=0 missing=0 lookup_us=4\n"
                "RT_SHADER_FRAME 1 draws=2 wait_us=0 blocked=0\nRT_SHADER_END\n")
            with redirect_stdout(StringIO()) as output:
                main(["--cold", str(root / "cold"), "--warm", str(root / "warm"),
                      "--prepared", str(root / "control"), "--cold-requests", tmp])
            body = output.getvalue()
            for private in (tmp, "777", "traceback"):
                self.assertNotIn(private, body)
            result = json.loads(body)
            times = result["cold"]["timings_us"]
            self.assertEqual(times["worker_handoff"]["median"], 1400)
            self.assertEqual(times["compile"]["maximum"], 910)
            self.assertEqual(times["guest_export"]["maximum"], 250)
            self.assertEqual(result["warm"]["status"], "truncated")
            self.assertEqual(result["prepared"]["lookups"]["prepared"], 2)
            self.assertIsNone(result["prepared"]["timings_us"]["restore"])
            self.assertEqual(result["prepared"]["wait_free_pct"], 100)

    def test_invalid_log_rejected_without_echo(self):
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "private"
            for row in ("RT_SHADER_QUEUE 1 new=1 joined=0", "RT_SHADER_IMPORT 1 projected=0 us=-1 ok=1",
                        DRAW + " draws=2", DRAW + "\n" + DRAW, DRAW.replace("blocked=1", "blocked=2"),
                        "RT_SHADER_STATS unique=2 dedup=0 completed=1 failed=0",
                        END + "\n" + MISS, "RT_SHADER_WAIT 2 us=/private/guest",
                        WINDOW + "\n" + WINDOW, WINDOW + " shown=3", WINDOW.replace(" shown=2", ""),
                        WINDOW.replace("shown=2", "shown=4"), WINDOW.replace("frames=5", "frames=4"),
                        WINDOW.replace("dropped=1", "dropped=-1"), WINDOW.replace("failed=1", "failed=/private"),
                        WINDOW.replace("frames=5", "frames=18446744073709551616")):
                path.write_text(row + "\n")
                with redirect_stderr(StringIO()) as error, self.assertRaises(SystemExit):
                    main(["--warm", str(path)])
                self.assertNotIn("private", error.getvalue())


if __name__ == "__main__":
    unittest.main()
