"""Run with python3 -B tests/cpu/test_fex_bench.py. No guest image needed."""

import csv
import json
import os
import tempfile
from pathlib import Path
import subprocess
import sys
import unittest
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import fex_bench as bench
import fex_compare


REGIONS = Path(sys.argv.pop()) if len(sys.argv) == 2 and Path(sys.argv[1]).is_file() else None


def frame(seq):
    values = [15, 6, 3, 15, 0, 25, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0,
              10, 20, 2, 40, 1, 1, 1, 0, 0, 0, 0, 0]
    return f"FEX_FRAME {seq} " + " ".join(str(seq * x) for x in values)


def sample(seq, a, b=None):
    buckets = {"normal.unsupported_vex": a}
    if b is not None:
        buckets["repeat_pc.memory_gpu"] = b
    return f"FEX_FALLBACK {seq} " + json.dumps(buckets)


class ArmTests(unittest.TestCase):
    rows = [frame(1), 'ARM_NATIVE 1 4 1 4 2 1 0 2 0', frame(2),
            'ARM_NATIVE 2 9 3 7 5 1 0 5 0',
            'ARM_NATIVE_THREADS workers=1 handoffs=10 gpu_owner_runs=0']

    def test_arm(self):
        r = bench.arm_report(self.rows, 1, 2, counters_only=True)
        self.assertEqual((r['charges'], r['fex_retired'], r['guest']), (3, 3, 15))
        self.assertEqual(r['fex_call_fraction'], 3/5)
        self.assertEqual(bench.arm_report(self.rows, 1, 2, required=False, counters_only=True), r)
        self.assertIsNone(bench.arm_report([], 1, 2, required=False))

    def test_arm_pc_profile_is_unscored(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "stderr.log").write_text("ARM_PC_SAMPLE enabled\n")
            for counters in (False, True):
                args = SimpleNamespace(output=root, counters_only=counters, backend="fexcore",
                                       reference=root, coverage_only=False)
                with self.assertRaisesRegex(ValueError, "diagnostic execution is unscored"):
                    bench.score(args, 0)

    def test_arm_corruption(self):
        for line in ('ARM_NATIVE 2 9 3 8 5 1 0 5 0', 'ARM_NATIVE 2 9 3 7 5 1 0 5 1',
                     'ARM_NATIVE 1 9 3 7 5 1 0 5 0', 'ARM_NATIVE 2 9 1 4 5 1 0 8 0'):
            with self.assertRaises(Exception):
                bench.arm_report([*self.rows[:3], line, self.rows[4]], 1, 2, counters_only=True)
        with self.assertRaises(Exception):
            bench.arm_report(self.rows[:-1], 1, 2)


class StaticTests(unittest.TestCase):
    rows = ["FEX_STATIC 1 shadow 1 1024 2 1 1 0 1 80",
            "FEX_STATIC 2 shadow 3 1124 4 4 3 1 2 100",
            "FEX_STATIC_TOTAL 3 1124 3"]

    def test_static_deltas(self):
        report = bench.static_report(self.rows, 1, 2, "shadow")
        self.assertEqual((report["charges"], report["checks"], report["partials"]), (100, 2, 1))
        zero = [f"FEX_STATIC {i} native 0 0 0 0 0 0 0 0" for i in (1, 2)]
        report = bench.static_report(zero + ["FEX_STATIC_TOTAL 0 0 0"], 1, 2, "native", True)
        self.assertFalse(report["exercised"])
        self.assertIsNone(bench.static_report([], 1, 2, "0"))

    def test_static_reject(self):
        for rows in (self.rows[:-1], self.rows[1:], self.rows * 2, self.rows[::-1],
                     [self.rows[0], self.rows[1].replace("1124", "3100"), "FEX_STATIC_TOTAL 3 3100 3"],
                     [self.rows[0], self.rows[1].replace("3 1 2", "2 1 2"), "FEX_STATIC_TOTAL 3 1124 2"],
                     [self.rows[0], self.rows[1].replace("4 4", "101 109"), self.rows[2]]):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                bench.static_report(rows, 1, 2, "shadow")
        for mode, counters in (("native", False), ("shadow", True), (None, False)):
            with self.assertRaises(ValueError):
                bench.static_report(self.rows, 1, 2, mode, counters)


class InversionTests(unittest.TestCase):
    rows = ["FEX_INVERT 1 shadow 2 4 60 4 3 1 2 0 0",
            "FEX_INVERT 2 shadow 3 4 64 6 5 3 3 1 0",
            "FEX_INVERT_TOTAL 3 64 3"]

    def test_partial_and_inactive(self):
        report = bench.invert_report(self.rows, 1, 2, "shadow")
        self.assertEqual((report["charges"], report["checks"], report["partials"]), (4, 1, 1))
        zero = [f"FEX_INVERT {i} native 0 0 0 0 0 0 0 0 0" for i in (1, 2, 3)]
        result = bench.invert_report(zero + ["FEX_INVERT_TOTAL 0 0 0"], 2, 3, "native", True)
        self.assertFalse(result["exercised"])
        self.assertIsNone(bench.invert_report([], 1, 2, None))

    def test_replay_matrix(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            oracle, a, b = [root / name for name in ("oracle", "a", "b")]
            for run in (oracle, a, b):
                run.mkdir()
                backend = "unicorn" if run == oracle else "fexcore"
                (run / "gameplay.json").write_text(json.dumps(dict(first=7, last=8, backend=backend)))
                (run / "stderr.log").write_text("")
                (run / "context.json").write_text('{"binary":"same"}')
                (run / "frames.csv").write_text(
                    "sequence,charged,native,services,fp_helpers,budget,runs,fallback_calls,"
                    "fallback_instructions,direct_jumps,unicorn_us,frame_ns\n"
                    "7,10,10,0,0,1,1,0,0,0,400,600000\n"
                    "8,20,20,0,0,2,2,0,0,0,800,1200000\n")
            with patch.object(fex_compare, "identity", return_value=1):
                self.assertEqual(fex_compare.compare(oracle, [a, b])[1]["cpu_ms"], 0.6)
                with self.assertRaisesRegex(ValueError, "repeated launch"):
                    fex_compare.compare(oracle, [a, a])
                csvfile = b / "frames.csv"
                csvfile.write_text(csvfile.read_text().replace("8,20,20", "8,21,21"))
                with self.assertRaisesRegex(ValueError, "work changed"):
                    fex_compare.compare(oracle, [a, b])
            with patch.object(fex_compare, "identity", side_effect=[1, 2]):
                with self.assertRaisesRegex(ValueError, "replay mismatch"):
                    fex_compare.compare(oracle, [a])

    def test_bad_experiment(self):
        for rows in (self.rows[:-1], self.rows[1:], self.rows * 2, self.rows[::-1],
                     [self.rows[0], self.rows[1].replace("64", "75"), "FEX_INVERT_TOTAL 3 75 3"],
                     [self.rows[0], self.rows[1].replace("3 1 0", "2 1 0"), "FEX_INVERT_TOTAL 3 64 2"]):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                bench.invert_report(rows, 1, 2, "shadow")
        for mode, counters in (("native", False), ("shadow", True), (None, False)):
            with self.assertRaises(ValueError):
                bench.invert_report(self.rows, 1, 2, mode, counters)


class MonitorClockTests(unittest.TestCase):
    # macOS uptime omits prior sleep, whereas the frame clock includes it.
    start = 60_000_000_000_000
    offset = 58_844_828_000_000
    load = start + 4_000_000_000
    retire = start + 500_000_000

    def poll(self, stamp, contended=False):
        return dict(clock="CLOCK_MONOTONIC_RAW", monotonic_ns=stamp,
                    uptime_ns=stamp - self.offset, contended=contended)

    def test_stamp_and_startup_across_large_sleep_offset(self):
        clocks = {4: self.start, 8: self.start - self.offset}
        timer = SimpleNamespace(CLOCK_MONOTONIC_RAW=4, CLOCK_UPTIME_RAW=8,
                                clock_gettime_ns=clocks.__getitem__)
        first = dict(contended=False)
        with patch.object(bench, "time", timer):
            bench.stamp_sample(first)
        self.assertEqual(first, self.poll(self.start))
        rows = [first, self.poll(self.load - 1, True), self.poll(self.load)]
        self.assertEqual(bench.check_monitor(iter(rows), self.load, self.retire), 0.5)
        with self.assertRaises(ValueError):
            bench.check_monitor(rows, self.load, self.start - 1)

    def test_contention_at_or_after_load_rejects_score(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            args = SimpleNamespace(output=root, load=2, frames=2)
            records = [dict(retire_ns=self.retire), dict(resume_ns=self.load)]
            (root / "stderr.log").write_text("".join("RT_FRAME " + json.dumps(r) + "\n" for r in records))
            for when in (self.load, self.load + 1):
                rows = [self.poll(self.start), self.poll(when, True), self.poll(self.load + 2)]
                (root / "load.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
                with self.subTest(when=when), self.assertRaisesRegex(ValueError, "contention"):
                    bench.score(args, 0)

    def test_monitor_rejects_unusable_or_mixed_samples(self):
        first, last = self.poll(self.start), self.poll(self.load)
        legacy = dict(monotonic_ns=first["uptime_ns"], contended=False)
        for rows in ([], [first], [legacy, last], [first, dict(last, clock="CLOCK_UPTIME_RAW")],
                     [first, dict(last, uptime_ns=None)], [first, dict(last, contended=0)],
                     [first, last, last], [first, last, self.poll(self.load - 1)]):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                bench.check_monitor(rows, self.load, self.retire)

    def test_monitor_rejects_accumulated_sleep(self):
        rows = [self.poll(self.start), self.poll(self.load), self.poll(self.load + 2_000_000_000)]
        rows[1]["uptime_ns"] -= 10_000_000
        self.assertEqual(bench.check_monitor(rows, self.load, self.retire), 0.5)
        rows[2]["uptime_ns"] -= 21_000_000
        with self.assertRaises(ValueError):
            bench.check_monitor(rows, self.load, self.retire)

    def test_exit_checks_sleep_but_does_not_count_as_a_load_poll(self):
        rows = [self.poll(self.start), self.poll(self.load)]
        end = self.poll(self.load + 1_000_000_000)
        del end["contended"]
        self.assertEqual(bench.check_monitor(rows, self.load, self.retire, exit_sample=end), 0.5)
        with self.assertRaisesRegex(ValueError, "no monitor sample"):
            bench.check_monitor(rows[:1], self.load, self.retire, exit_sample=end)
        end["uptime_ns"] -= 21_000_000
        with self.assertRaisesRegex(ValueError, "drift or sleep"):
            bench.check_monitor(rows, self.load, self.retire, exit_sample=end)


class GameplayLagTests(unittest.TestCase):
    def test_explicit_backend_selectors(self):
        for backend, expected in (("unicorn", "--experimental-native-blocks"),
                                  ("fexcore", "--experimental-fexcore"),
                                  ("fexcore-aot", "--experimental-fexcore-aot")):
            with self.subTest(backend=backend):
                self.assertEqual(bench.backend_selector(backend), expected)

    def test_fex_elapsed(self):
        # Reverse order and include a first-use frame just above the target.
        rows = {seq: {"fex_ns": ns, "compile_ns": 10}
                for seq, ns in enumerate(range(30_000_060, 29_999_940, -1), 1821)}
        self.assertEqual(bench.fex_elapsed(rows), dict(
            frames=120, mean_ms=30.0000005, median_ms=30.0000005,
            p95_ms=30.000054, p99_ms=30.000059, frames_at_or_below_30ms=60))
        rows[1821]["fex_ns"] = -1
        for invalid in (rows, {}):
            with self.assertRaisesRegex(ValueError, "elapsed counter"):
                bench.fex_elapsed(invalid)

    def test_lag_manifest_and_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "image").write_bytes(b"test")
            (root / "index.json").write_text("{}")
            args = SimpleNamespace(image=root / "image", shaders=root, load=1804, count=120,
                                   marker=[1, 2], skip=17, dispatches=[3, 4], reference=None,
                                   async_gameplay=False)
            control = root / "control"
            control.mkdir()
            bench.save_inputs(args, control)
            original = dict(image=bench.bench.digest(args.image), shaders=bench.bench.digest(root / "index.json"),
                            load=1804, frames=120, marker=[1, 2], skip=17, dispatches=[3, 4])
            self.assertEqual((control / "inputs.json").read_text(), json.dumps(original, indent=2) + "\n")
            prefix = ["--benchmark-advance", "--long-frame-after", "1803"]
            self.assertEqual(bench.gameplay_options(args), prefix + ["--experimental-frame-lag=0"])
            args.async_gameplay = True
            args.reference = control
            self.assertEqual(bench.gameplay_options(args), prefix + ["--experimental-frame-lag=1"])
            with self.assertRaisesRegex(ValueError, "inputs changed"):
                bench.save_inputs(args, root)
            args.reference = None
            bench.save_inputs(args, control)
            args.reference = control
            bench.save_inputs(args, root)
            args.async_gameplay = False
            with self.assertRaisesRegex(ValueError, "inputs changed"):
                bench.save_inputs(args, root)

    def test_reported_lag(self):
        bench.check_lag([dict(frame_lag=0)], 0)
        cross = dict(frame_lag=1, cross_frame=True)
        bench.check_lag([cross, dict(frame_lag=1)], 1)
        for bad in ({}, dict(frame_lag=0), dict(frame_lag=True)):
            with self.assertRaisesRegex(ValueError, "wrong frame lag"):
                bench.check_lag([cross, bad], 1)
        with self.assertRaisesRegex(ValueError, "no cross-frame progress"):
            bench.check_lag([dict(frame_lag=1)], 1)

    def test_extended_index_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            for name in ("image", "index.json", "metal-cache.conf", "prepare_live_shader_handoff.py",
                         "inspect_continuation_export.py", "regenerate_frame_pack.sh"):
                (root / name).write_text("fixture")
            args = SimpleNamespace(image=root / "image", shaders=root, load=1804, count=120,
                                   marker=[1, 2], skip=17, dispatches=[3, 4], reference=None,
                                   async_gameplay=False, shader_exporter=root, output=root / "control")
            self.assertEqual(bench.gameplay_options(args)[-5:], [
                "--shader-exporter", str(root), "--shader-requests",
                str(args.output / "observations" / "shader-requests"), "--no-shader-prep"])
            args.output.mkdir()
            bench.save_inputs(args, args.output)
            args.reference = args.output
            args.output = root / "candidate"
            args.output.mkdir()
            bench.save_inputs(args, args.output)
            (root / "metal-cache.conf").write_text("changed")
            with self.assertRaisesRegex(ValueError, "inputs changed"):
                bench.save_inputs(args, args.output)
            args.shader_exporter = None
            with self.assertRaisesRegex(ValueError, "inputs changed"):
                bench.save_inputs(args, args.output)


class FallbackTests(unittest.TestCase):
    def setUp(self):
        self.legacy = ["CPU_BACKEND fexcore", frame(1), frame(2), frame(3),
                       "FEX_STATS " + json.dumps(dict(native_instructions=18, dispatches=3,
                            fallback_calls=6, fallback_instructions=18, fallback_ns=60))]
        self.samples = [sample(1, [2, 6, 20]), sample(2, [3, 8, 22], [1, 4, 18]),
                        sample(3, [4, 9, 40], [2, 9, 20]),
                        sample("total", [4, 9, 40], [2, 9, 20])]

    def test_counters_only(self):
        stats = dict(native_instructions=18, dispatches=3, fallback_calls=6,
                     fallback_instructions=18, fallback_ns=0, native_ns=0, cold_ns=0)
        lines = ["CPU_BACKEND fexcore", "FEX_TIMING counters_only", "FEX_TIMING_SKIPPED_RUNS 3",
                 "FEX_STATS " + json.dumps(stats), sample("total", [6, 18, 0])]
        for seq in range(1, 4):
            fields = frame(seq).split()
            for index in (3, 5, 11, 16, 17, 19):
                fields[2 + index] = "0"
            lines.extend([" ".join(fields), sample(seq, [2 * seq, 6 * seq, 0]),
                          f"FEX_COMPILE {seq} {seq} {seq * 7} 80 4"])
        with self.assertRaisesRegex(ValueError, "counters-only"):
            bench.check_backend(lines, "fexcore")
        for bad in (lines[2:], lines[:1] + lines[2:], lines + lines[1:2],
                    lines[:2] + ["FEX_TIMING_SKIPPED_RUNS 2"] + lines[3:],
                    lines[:3] + ["FEX_STATS " + json.dumps(dict(stats, cold_ns=1))] + lines[4:]):
            with self.assertRaises(ValueError):
                bench.check_backend(bad, "fexcore", counters_only=True)
        launch = bench.check_backend(lines, "fexcore", counters_only=True)
        rows = {}
        summary = bench.steady(lines, 1, 3, counters_only=True, per_frame=rows)
        for record in (summary, launch):
            bucket = record["fallback_reasons"]["normal.unsupported_vex"]
            self.assertEqual(set(bucket), {"calls", "instructions", "instruction_fraction"})
        for record in (launch, summary, *rows.values()):
            self.assertFalse(set(record) & (bench.DISABLED_TIMERS | {
                "native_ns", "cold_ns", "dispatcher_overhead_ms", "engine_residual_ms",
                "fex_time_fraction", "fallback_time_fraction"}))
        self.assertEqual(rows[2]["fallback_instructions"], 6)
        self.assertEqual(rows[3]["compile_ns"], 7)
        with self.assertRaisesRegex(ValueError, "lookup timing"):
            bench.steady(lines + ["FEX_LOOKUP 1 0 0"], 1, 3, counters_only=True)
        with self.assertRaisesRegex(ValueError, "unexpected detailed timer"):
            bench.steady([frame(1)] + lines[6:], 1, 3, counters_only=True)

    def test_steady_frame_csv(self):
        extra = [f"FEX_COMPILE {seq} {seq} {ns} 80 4" for seq, ns in enumerate((3, 8, 10), 1)]
        extra += [f"FEX_LOOKUP {seq} 1 {seq * 2}" for seq in range(1, 4)]
        deltas = {}
        summary = bench.steady(self.legacy + extra, 1, 3, per_frame=deltas)
        self.assertEqual(list(deltas), [2, 3])
        for key in deltas[2]:
            self.assertEqual(deltas[2][key] + deltas[3][key], summary[key] * 2)
        records = [dict(sequence=i, guest_ret_ns=ret, retire_ns=gpu, dispatches=7,
                        fast_service_returns=2, gpu_us=3, unicorn_us=4)
                   for i, (ret, gpu) in enumerate(((10, 9), (18, 21), (33, 30)), 1)]
        records[2]["guest_and_services_us"] = 6
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "frames.csv"
            bench.write_frame_csv(path, records, 1, deltas)
            with path.open(newline="") as stream:
                rows = list(csv.DictReader(stream))
            self.assertEqual([r["frame_ns"] for r in rows], ["11", "12"])
            self.assertEqual([r["compile_ns"] for r in rows], ["5", "2"])
            self.assertEqual([r["guest_and_services_us"] for r in rows], ["", "6"])
            self.assertEqual(rows[0]["fallback_instructions"], "6")
            self.assertEqual(rows[1]["lookup_ns"], "2")
            with self.assertRaisesRegex(ValueError, "counter window"):
                bench.write_frame_csv(path, records, 2, deltas)
            bench.write_frame_csv(path, records, 1, {})
            with path.open(newline="") as stream:
                control = list(csv.DictReader(stream))
            self.assertEqual(control[1]["unicorn_us"], "4")
            self.assertNotIn("native", control[1])

    def test_checked_lookup_counters(self):
        samples = ["FEX_LOOKUP 1 10 120", "FEX_LOOKUP 2 10 120", "FEX_LOOKUP 3 15 172"]
        stats = bench.steady(self.legacy + samples, 1, 3)
        self.assertEqual(stats["lookup_probes"], 2.5)
        self.assertEqual(stats["lookup_ns"], 26)
        legacy = bench.steady(self.legacy, 1, 3)
        self.assertNotIn("lookup_probes", legacy)
        self.assertNotIn("lookup_ns", legacy)
        for bad in (samples[1:], samples + samples[:1], samples + ["FEX_LOOKUP 4 15 172"],
                    ["FEX_LOOKUP 1 -1 0", *samples[1:]],
                    [samples[0], "FEX_LOOKUP 2 9 130", samples[2]],
                    [samples[0], "FEX_LOOKUP 2 11 119", samples[2]],
                    [*samples[:2], "FEX_LOOKUP 3 15"]):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                bench.steady(self.legacy + bad, 2, 3)

    def check_opcodes(self, lines):
        buckets = bench.fallback_rows([line.replace("FEX_OPCODES ", "FEX_FALLBACK ", 1)
                                       for line in lines if line.startswith("FEX_OPCODES ")])
        totals = bench.fallback_rows(lines)
        self.assertEqual(buckets.keys(), totals.keys())
        for seq, row in buckets.items():
            sums = {}
            for key, values in row.items():
                policy, reason, encoding = key.split(".", 2)
                self.assertIn(reason, ("unsupported", "unsupported_0f", "vex_move"))
                if reason == "vex_move":
                    kind, encoding = encoding.split(".", 1)
                    self.assertIn(kind, ("high_guard", "unhandled"))
                self.assertRegex(encoding, r"^(?:partial|op(?:0f(?:38|3a)?)?[0-9a-f]{2}|m[0-9]+[.]op[0-9a-f]{2}[.]pp[0-3][.]w[01][.]l[01][.](?:reg|mem|none|partial))$")
                target = sums.setdefault(policy + "." + reason, [0, 0, 0])
                for i, value in enumerate(values):
                    target[i] += value
            self.assertEqual(sums, {k: v for k, v in totals[seq].items()
                                    if k.partition(".")[2] in ("unsupported", "unsupported_0f", "vex_move")})
        return buckets["total"]

    def test_opcode_accounting(self):
        lines = ['FEX_FALLBACK total {"normal.vex_move":[3,8,10],"repeat_pc.unsupported":[1,2,3],'
                 '"repeat_pc.unsupported_0f":[2,5,6]}',
                 'FEX_OPCODES total {"normal.vex_move.high_guard.op89":[1,2,3],'
                 '"repeat_pc.unsupported_0f.op0fc8":[1,3,4],"repeat_pc.unsupported_0f.partial":[1,2,2],'
                 '"normal.vex_move.unhandled.m1.op10.pp3.w0.l1.mem":[2,6,7],'
                 '"repeat_pc.unsupported.op0fc8":[1,2,3]}']
        self.check_opcodes(lines)
        with self.assertRaises(AssertionError):
            self.check_opcodes([lines[0], lines[1].replace("[2,6,7]", "[2,6,8]")])

    @unittest.skipUnless(os.getenv("PS5_TEST_FEX_FLOAT"), "requires the FEX float test executable")
    def test_packed_execution(self):
        run = subprocess.run([os.environ["PS5_TEST_FEX_FLOAT"]], capture_output=True, check=True, text=True)
        rows = [dict(item.split("=") for item in line.split()[1:])
                for line in run.stderr.splitlines() if line.startswith("FEX_REGIONS ")]
        self.assertEqual(len(rows), 2)
        for row in rows:
            self.assertGreaterEqual(int(row["packed_ops"]), 4)

    @unittest.skipUnless(REGIONS, "requires the FEX region test executable")
    def test_region_counters(self):
        run = subprocess.run([REGIONS], capture_output=True, check=True, text=True,
                             env={**os.environ, "PS5_FEX_VEX_PROFILE": "1"})
        start = None
        seen = []
        for line in run.stderr.splitlines():
            if line.startswith("CPU_BACKEND "):
                start = [line]
            elif start is not None:
                start.append(line)
                if line.startswith("FEX_REGIONS "):
                    regions = dict(field.split("=") for field in line.split()[1:])
                    self.assertGreater(int(regions["fused"]), 0)
                    self.assertGreaterEqual(int(regions["triples"]), 8)
                    self.assertGreater(int(regions["side_exits"]), 0)
                    self.assertGreater(int(regions["memory_links"]), 0)
                    self.assertGreater(int(regions["fallthrough_links"]), 0)
                if line.startswith("FEX_IR "):
                    ir = dict(field.split("=") for field in line.split()[1:])
                    self.assertGreater(int(ir["hits"]), 0)
                    self.assertGreater(int(ir["misses"]), 0)
                    self.assertGreater(int(ir["continued"]), 0)
                    self.assertGreater(int(ir["late_misses"]), 0)
                    self.assertGreater(int(ir["linked"]), 0)
                    self.assertGreaterEqual(int(ir["tail_misses"]), 2)
                if line.startswith("FEX_STATS "):
                    if os.getenv("PS5_TEST_EXPECT_FEX_IR") == "1":
                        self.assertEqual(sum(row.startswith("FEX_IR ") for row in start), 1)
                    opcodes = self.check_opcodes(start)
                    self.assertTrue(any(k.endswith(".unsupported.op0fc8") for k in opcodes))
                    backend = start[0].split()[1]
                    stats = bench.check_backend(start, backend)["fallback_reasons"]
                    for reason in ("memory_gpu", "memory_alignment", "memory_read", "memory_write",
                                   "budget", "checkpoint", "poll"):
                        self.assertGreater(stats["normal." + reason]["instructions"], 0)
                    self.assertEqual(stats["normal.code_fetch"]["instructions"], 0)
                    self.assertGreater(stats["normal.code_fetch"]["calls"], 0)
                    seen.append(backend)
                    start = None
        self.assertEqual(seen, ["fexcore", "fexcore-aot"])

    def test_retained_probe_attribution(self):
        # A historical trigger is exclusive of both the old profit bucket
        # and the optional opcode breakdown of actual decoder exits.
        data = {"normal.profit.unsupported": [2, 6, 20],
                "repeat_pc.profit.vex_move": [1, 2, 10],
                "exit_limit.profit.unsupported_0f": [1, 3, 15],
                "normal.profit": [1, 4, 12],
                "normal.unsupported": [1, 3, 3]}
        lines = ["FEX_FALLBACK total " + json.dumps(data),
                 'FEX_OPCODES total {"normal.unsupported.op9f":[1,3,3]}']
        self.check_opcodes(lines)
        report = bench.check_backend(self.legacy + lines, "fexcore")["fallback_reasons"]
        self.assertEqual(set(report), set(data))
        self.assertEqual(report["normal.profit.unsupported"]["time_fraction"], 1 / 3)
        data["normal.profit"] = [3, 10, 32]
        with self.assertRaises(ValueError):
            bench.check_backend(self.legacy + ["FEX_FALLBACK total " + json.dumps(data)], "fexcore")

    def test_shares(self):
        lines = self.legacy + self.samples
        totals = bench.check_backend(lines, "fexcore")["fallback_reasons"]
        self.assertEqual(totals["normal.unsupported_vex"]["instructions"], 9)
        stats = bench.steady(lines, 1, 3)
        self.assertEqual(stats["fallback_instructions"], 6)
        self.assertEqual(stats["fallback_reasons"]["repeat_pc.memory_gpu"],
                         dict(calls=1, instructions=4.5, ns=10, instruction_fraction=.75,
                              time_fraction=.5))

    def test_coverage_metrics(self):
        stats = bench.steady(self.legacy + self.samples, 1, 3)
        rows = [[2, 15, 6, .4], [3, 15, 6, .4]]
        report = bench.coverage_metrics(stats, rows)
        self.assertEqual(report["timing"], "excluded")
        self.assertEqual(report["native_fraction"], .4)
        self.assertEqual(report["diagnostic_fex_time_fraction"], .25)
        self.assertEqual(report["diagnostic_fallback_time_fraction"], .5)
        self.assertEqual(report["per_frame"]["charged"], 15)
        self.assertEqual(report["frames_at_95"], 0)
        self.assertEqual(bench.coverage_metrics(stats, [[2, 20, 19, .95]])["frames_at_95"], 1)
        with self.assertRaises(ValueError):
            bench.coverage_metrics(stats, [[2, 0, 0, 0]])
        with self.assertRaises(ValueError):
            bench.coverage_metrics(bench.steady(self.legacy, 1, 3), rows)

    def test_dispatch(self):
        legacy = bench.steady(self.legacy, 1, 3)
        self.assertNotIn("chained", legacy)
        self.assertEqual(legacy["dispatcher_overhead_ms"], 5 / 1e6)
        self.assertEqual(legacy["engine_residual_ms"], 10 / 1e6)
        self.assertEqual(legacy["instructions_per_fex_call"], 2)
        lines = [frame(i) + f" {6*i} {3*i} {2*i} {i}" for i in range(1, 4)]
        stats = bench.steady(lines, 1, 3)
        self.assertEqual([stats[k] for k in ("block_exits", "chained", "fused", "side_exits")],
                         [6, 3, 2, 1])
        for bad in [frame(3), frame(3) + " 18 6 9 3"]:
            with self.assertRaises(ValueError):
                bench.steady(lines[:2] + [bad], 1, 3)

    def test_checked_moves(self):
        def linked(i):
            fields = frame(i).split()
            fields[25] = str(5 * i)  # cumulative loads
            return " ".join(fields) + f" {6*i} {3*i} {2*i} {i}"
        lines = [linked(i) for i in range(1, 4)]
        self.assertNotIn("ir_hits", bench.steady(lines, 1, 3))
        empty = [line + " 0 0 0 0" for line in lines]
        self.assertIsNone(bench.steady(empty, 1, 3)["ir_hit_fraction"])
        checked = [line + suffix for line, suffix in zip(lines,
                   [" 4 2 3 1", " 7 3 5 2", " 10 4 7 3"])]
        stats = bench.steady(checked, 1, 3)
        self.assertEqual([stats[k] for k in ("ir_hits", "ir_misses", "ir_continued",
                         "ir_late_misses", "ir_hit_fraction")], [3, 1, 2, 1, .75])
        for suffix in ("", " 7", " 3 3 3 1", " 7 3 7 2", " 7 3 5 3",
                       " 7 3 3 2", " 10 3 5 2", " 7 6 5 2", " 7 3 5 2 1"):
            with self.subTest(suffix=suffix), self.assertRaises(ValueError):
                bench.steady([checked[0], lines[1] + suffix, checked[2]], 1, 3)

    def test_csv(self):
        stats = bench.steady(self.legacy + self.samples, 1, 2)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "fallback.csv"
            bench.write_fallback_csv(path, stats)
            with path.open() as stream:
                rows = list(csv.DictReader(stream))
        self.assertEqual(rows[0]["policy"], "repeat_pc")
        self.assertEqual(float(rows[0]["fallback_time_pct"]), 90)
        self.assertEqual(float(rows[0]["engine_time_pct"]), 45)
        self.assertAlmostEqual(float(rows[0]["guest_instruction_pct"]), 400 / 15)

    def test_legacy(self):
        self.assertNotIn("fallback_reasons", bench.check_backend(self.legacy, "fexcore"))
        self.assertNotIn("fallback_reasons", bench.steady(self.legacy, 1, 3))

    def test_bad_frame(self):
        for bad in ([], [self.samples[1]] * 2, [sample(2, [3, 5, 22], [1, 7, 18])],
                    [sample(2, [3, 8, 21], [1, 4, 18])], [sample(2, [True, 8, 22])]):
            with self.assertRaises(ValueError):
                bench.steady(self.legacy + self.samples[:1] + bad + self.samples[2:], 1, 3)

    def test_bad_launch(self):
        for extra in ([], [sample("total", [4, 10, 40], [2, 9, 20])]):
            with self.assertRaises(ValueError):
                bench.check_backend(self.legacy + self.samples[:-1] + extra, "fexcore")


if __name__ == "__main__":
    unittest.main()
