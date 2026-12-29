import copy
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import shader_perf as perf
from shader_perf_aw import AW_DRAWS, _cold, _guest_export, _pixels, _store_timings
from shader_perf_pathless import execute


def report():
    cases = [(f"aw-{i}", n) for i, n in AW_DRAWS.items()]
    cases += [(f"pixel-{i}", 1) for i in range(457)]
    return dict(profile={"version": 1}, rows=[
        dict(id=name, draws=count, cold_ms=200, persistent_ms=40, resident_ms=.01,
             resident_p95_ms=.02, input_sha256="a"*64, output_sha256="b"*64)
        for name, count in cases])


class ShaderPerfTests(unittest.TestCase):
    def test_baseline(self):
        saved = json.loads(perf.BASELINE.read_text())
        self.assertEqual(perf.compare(saved, saved), [])
        self.assertEqual(sum(AW_DRAWS.values()), 42)
        summary = perf.summarize(saved["rows"])
        self.assertIsNone(summary["aw"].pop("guest_export_ms"))
        for cohort, metrics in saved["summary"].items():
            for stats in metrics.values():
                stats["count"] = 13 if cohort == "aw" else 457
        self.assertEqual(summary, saved["summary"])

    def test_phase_samples_and_setup(self):
        current = report()
        draws = iter(range(1, 43))
        for row in current["rows"][:13]:
            pipeline = [next(draws) for _ in range(row["draws"])]
            row.update(worker_setup_ms=250, worker_cold_ms=120, guest_export_ms=7,
                       phases_ms={k: pipeline if k.endswith("pipeline") else [2, 3] for k in perf.PHASE_KEYS})
        self.assertEqual(perf.compare(report(), current), [])
        summary = perf.summarize(current["rows"])["aw"]
        self.assertEqual(summary["worker_setup_ms"]["count"], 1)
        self.assertEqual(summary["guest_export_ms"]["count"], 13)
        self.assertEqual(summary["cold_metal_compile_ms"]["count"], 26)
        self.assertEqual(summary["worker_pipeline_ms"], dict(count=42, median=21.5, p95=40, maximum=42))
        for key, values in (("cold_metal_link", []), ("worker_metal_compile", [1]),
                            ("worker_spirv_translate", [1, float("nan")]), ("retained_pipeline", [2])):
            with patch.dict(current["rows"][0]["phases_ms"], {key: values}), self.assertRaises(ValueError):
                perf.validate(current["rows"])
        for key, value in (("worker_setup_ms", 999), ("guest_export_ms", None), ("phases_ms", {})):
            with patch.dict(current["rows"][0], {key: value}), self.assertRaises(ValueError):
                perf.validate(current["rows"])

    def test_tool_calls_counted_separately(self):
        import metal_pack
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            def build(*args):
                for tool in ("translate_stage", "metal", "metal", "metallib", "spirv-val"):
                    metal_pack.run(root / tool)
                return 0, 4
            with patch.object(metal_pack, "run") as invoke, patch(
                    "shader_perf_aw.perf_counter_ns", side_effect=range(0, 10000000, 1000000)):
                elapsed, phases = _cold(root, root / "translate_stage", root, root,
                                        SimpleNamespace(build_verified=build))
                self.assertIs(metal_pack.run, invoke)
                self.assertEqual(invoke.call_count, 5)
            self.assertEqual(elapsed, 9)
            self.assertEqual(phases, dict(spirv_translate=[1], metal_compile=[1, 1], metal_link=[1]))

    def test_guest_export_requires_identical_files(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            for folder in ("export", "guest-export"):
                output = root / folder
                output.mkdir()
                (output / "frame.json").write_text('{"available_pairs":0,"draw_count":2,"sequence":981}')
            with patch("shader_perf_aw.subprocess.run", return_value=SimpleNamespace(returncode=3)) as run:
                self.assertGreater(_guest_export("first_draw", root), 0)
                self.assertEqual(run.call_args.kwargs["env"]["ANYPS5_NO_SHADER_CACHE"], "1")
                (root / "guest-export/unexpected.spv").write_bytes(b"changed")
                with self.assertRaisesRegex(ValueError, "guest export mismatch"):
                    _guest_export("first_draw", root)

    def test_pipeline_samples_require_complete_readback_and_timings(self):
        result = SimpleNamespace(stdout=bytes(2048), stderr=b"AW_PIPELINE ns=100000\nAW_PIPELINE ns=250000\n")
        with patch("shader_perf_aw._run", return_value=result), patch("shader_perf_aw._digest"):
            self.assertEqual(_pixels("probe", Path(), 2)[1], [.1, .25])
            result.stderr = b"AW_PIPELINE ns=100000\n"
            with self.assertRaisesRegex(ValueError, "pipeline timing"):
                _pixels("probe", Path(), 2)
            result.stdout = b""
            with self.assertRaisesRegex(ValueError, "incomplete projection readback"):
                _pixels("probe", Path(), 2)

    def test_missing_duplicate_and_replaced_cases(self):
        for mode in ("missing", "duplicate", "renamed"):
            before = report()
            after = copy.deepcopy(before)
            if mode == "missing":
                after["rows"].pop()
            else:
                after["rows"][-1]["id"] = "pixel-999" if mode == "renamed" else "pixel-0"
            with self.assertRaises(ValueError):
                perf.compare(before, after)

    def test_stale_wrong_and_nonfinite(self):
        for key, value in [("input_sha256", "f"*64), ("output_sha256", "f"*64),
                           ("cold_ms", float("nan")), ("persistent_ms", 0),
                           ("resident_ms", 20), ("draws", 3)]:
            after = report()
            after["rows"][0][key] = value
            with self.assertRaises(ValueError):
                perf.compare(report(), after)

    def test_tail_regression_and_noise(self):
        after = report()
        after["rows"][0]["resident_ms"] = .019
        self.assertFalse(perf.compare(report(), after))
        after["rows"][0]["cold_ms"] = 400
        self.assertEqual(perf.compare(report(), after), ["aw cold_ms p95 200 -> 400"])

    def test_worker_timings_preserve_cold_gate(self):
        worker = report()
        for row in worker["rows"][:13]:
            row.update(worker_cold_ms=100, worker_setup_ms=250)
        self.assertEqual(perf.compare(report(), worker), [])
        with self.assertRaisesRegex(ValueError, "missing worker"):
            perf.compare(worker, report())
        changed = copy.deepcopy(worker)
        changed["rows"][0]["worker_cold_ms"] = 150
        self.assertEqual(perf.compare(worker, changed), ["aw worker_cold_ms p95 100 -> 150"])
        changed["rows"][0]["cold_ms"] = 400
        self.assertEqual(perf.compare(report(), changed), ["aw cold_ms p95 200 -> 400"])
        changed["rows"][0].pop("worker_setup_ms")
        with self.assertRaisesRegex(ValueError, "worker_setup_ms"):
            perf.validate(changed["rows"])

    def test_platform_change(self):
        after = report()
        after["profile"]["version"] = 2
        with self.assertRaises(ValueError):
            perf.compare(report(), after)

    def test_aw_units_and_sequence(self):
        row = b"981,2,13000,800,1200,37,60\n"
        self.assertEqual(_store_timings(row, 981, 2)["resident_ms"], .037)
        with self.assertRaises(ValueError):
            _store_timings(row, 2020, 17)

    def test_pathless_detects_miss_or_changed_bit(self):
        with TemporaryDirectory() as tmp:
            directory = Path(tmp)
            (directory / "expected.bin").write_bytes(b"\x00\x80")
            timing = b"PREP first_ms=40 cached_ms=1 p95_ms=2\nRESIDENT exact=1\n"
            archive = b"RT_PIPELINES archive_loaded=1 requests=1 archive_hits=1\n"
            for data, log, reason in [(b"\x00\x80", timing, RuntimeError),
                                      (b"\x00\x81", timing + archive, ValueError)]:
                result = SimpleNamespace(returncode=0, stderr=log, stdout=data)
                with patch("shader_perf_pathless.subprocess.run", return_value=result), self.assertRaises(reason):
                    execute("execute_draw", directory, "persistent", directory / "archive")


if __name__ == "__main__":
    unittest.main()
