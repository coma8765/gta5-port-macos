"""Check the experiment report independently of CPU availability."""
from contextlib import redirect_stderr
from io import StringIO
import json
import os
import tempfile
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch

import serialized

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = json.loads((ROOT / "docs/plan/ps5-macos-platform/result.schema.json").read_text())


def worker(command, timeout):
    if command[0].name == "cpu_test":
        return b'{"contexts_started":2,"cancellation_ms":0.2}'
    if command[1] in ("bench", "bench-pair"):
        pair = command[1] == "bench-pair"
        batch = dict(p50_ms=3, p95_ms=12 if pair else 8, switches=4000 if pair else 0)
        return json.dumps(dict(mode="serialized_pair" if pair else "single", contexts=2 if pair else 1,
                               service_batch_us=5, batches=[batch] * 3))
    return b""


class SerializedReport(unittest.TestCase):
    def setUp(self):
        mode = patch.dict(os.environ, PS5_EXPERIMENT_ARM_NATIVE="0")
        mode.start()
        self.addCleanup(mode.stop)

    def result(self, side_effect, status, reason, stage):
        with patch("subprocess.check_output", side_effect=side_effect):
            report = serialized.measure(Path("build"))
        for field in SCHEMA["required"]:
            value = report[field]
            spec = SCHEMA["properties"][field]
            if "const" in spec:
                self.assertEqual(value, spec["const"])
            if "enum" in spec:
                self.assertIn(value, spec["enum"])
            if spec.get("type") == "string":
                self.assertIsInstance(value, str)
                self.assertGreaterEqual(len(value), spec["minLength"])
        self.assertEqual((report["status"], report["reason"], report["last_stage"]),
                         (status, reason, stage))
        return report

    def test_success(self):
        report = self.result(worker, "pass", "ok", "benchmark_complete")
        self.assertEqual(report["baseline"]["timing"], "within_target")
        self.assertEqual(report["benchmark"]["timing"], "profile")
        self.assertEqual(report["worst_p95_ms"], 12)

    def test_native_cancellation_diagnostics(self):
        def control(command, timeout, **kwargs):
            if command[0].name != "cpu_test":
                self.assertEqual(kwargs, {})
                return worker(command, timeout)
            self.assertEqual(timeout, 10)
            self.assertEqual(kwargs.keys(), {"stderr"})
            self.assertEqual(os.environ["PS5_EXPERIMENT_ARM_NATIVE"], "1")
            os.write(kwargs["stderr"].fileno(),
                     b"ARM_NATIVE_THREADS workers=1 handoffs=0 gpu_owner_runs=0\r\nARM_WARM test\n")
            if failure:
                os.write(kwargs["stderr"].fileno(), b"x" * 4096 + b"FEX_STATS test\rdiagnostic")
                raise failure
            return worker(command, timeout) if status == "pass" else b"{}"

        for failure, status, reason in (
                (None, "pass", "ok"), (None, "fail", "invalid_worker_result"),
                (subprocess.CalledProcessError(77, "cpu_test"), "blocked", "host_unavailable"),
                (subprocess.CalledProcessError(1, "cpu_test"), "fail", "worker_failed"),
                (subprocess.TimeoutExpired("cpu_test", 10), "fail", "worker_timeout")):
            with self.subTest(reason=reason), patch.dict(os.environ, PS5_EXPERIMENT_ARM_NATIVE="1"), \
                    redirect_stderr(StringIO()) as log:
                report = self.result(control, status, reason, "benchmark_complete" if status == "pass"
                                     else "cold_launches_complete")
                diagnostics = log.getvalue().splitlines()
                self.assertTrue(all(line.startswith("[cpu_test] ") for line in diagnostics))
                self.assertEqual(diagnostics.count("[cpu_test] ARM_WARM test"), 100 if status == "pass" else 1)
                if failure:
                    self.assertEqual(diagnostics[-1], "[cpu_test] diagnostic")
                if status == "pass":
                    self.assertEqual(report["cancellations"], 100)

    def reject_sample(self, mode, field, value):
        def invalid(command, timeout):
            result = worker(command, timeout)
            if command[-1] != mode:
                return result
            sample = json.loads(result)
            # A single bad middle batch can be hidden by max().
            target = sample if field == "service_batch_us" else sample["batches"][1]
            target[field] = value
            return json.dumps(sample)

        with self.subTest(mode=mode, field=field, value=value):
            stage = "baseline_complete" if mode == "bench-pair" else "scheduling_complete"
            report = self.result(invalid, "fail", "invalid_worker_result", stage)
            self.assertNotIn("timing", report)
            json.dumps(report, allow_nan=False)

    def test_qualification_gate(self):
        config = dict(version="2.1.4", build="Release", page_size=16384, compiler="test")
        cases = [
            (0, "run", "run", "", "pass", "ok"),
            (0, "skipped", "run", "", "blocked", "missing_controls"),
            (0, "notrun", "run", "", "blocked", "missing_controls"),
            (8, "notrun", "run", "", "blocked", "missing_controls"),
            (8, "notrun", "fail", "", "fail", "control_failed"),
            (8, "notrun", "run", "<failure/>", "fail", "control_failed"),
            (0, "notrun", "run", "<error/>", "fail", "control_failed"),
            (8, "run", "run", "", "fail", "control_failed"),
            (1, "notrun", "run", "", "fail", "control_failed"),
            (1, None, None, "", "fail", "qualification_failed"),
        ]
        for code, startup, cpu, detail, expected, reason in cases:
            def controls(command, **kwargs):
                if startup is not None:
                    statuses = {"runtime.startup": startup, "cpu_control": cpu}
                    rows = "".join(f'<testcase name="{name}" status="{statuses.get(name, "run")}">'
                                   f'{detail if name == "cpu_control" else ""}</testcase>'
                                   for name in serialized.CONTROLS)
                    command[-1].write_text(f"<testsuite>{rows}</testsuite>")
                return subprocess.CompletedProcess(command, code)

            with self.subTest(code=code, startup=startup, cpu=cpu, detail=detail), \
                    patch("platform.machine", return_value="arm64"), \
                    patch("platform.mac_ver", return_value=("26", (), "")), \
                    patch("subprocess.check_output", return_value=json.dumps(config)), \
                    patch("subprocess.run", side_effect=controls), \
                    patch("serialized.measure", return_value=dict(status="pass", reason="ok",
                          baseline={"worst_p95_ms": 17}, benchmark={"worst_p95_ms": 8})) as measure:
                report = serialized.qualify(Path("build"))
                self.assertEqual(report["status"], expected)
                self.assertEqual(report["reason"], reason)
                self.assertFalse(report["private_eligible"])
                if expected == "pass":
                    self.assertEqual(report["real_time"], "over_budget")
                else:
                    measure.assert_not_called()
                    self.assertNotIn("real_time", report)

    def test_correctness_only(self):
        def controls(command, **kwargs):
            self.assertIn(serialized.PATTERN, command)
            rows = "".join(f'<testcase name="{name}" status="run"/>' for name in serialized.CONTROLS)
            command[-1].write_text(f"<testsuite>{rows}</testsuite>")
            return subprocess.CompletedProcess(command, 0)

        with patch("platform.machine", return_value="arm64"), \
                patch("platform.mac_ver", return_value=("26", (), "")), \
                patch("serialized.configuration", return_value=dict(version="2.1.4", build="Release")), \
                patch("subprocess.run", side_effect=controls), \
                patch("subprocess.check_output", side_effect=worker) as calls:
            result = serialized.qualify(Path("build"), correctness_only=True)
        self.assertEqual(len(result["controls"]), 14)
        for key, value in serialized.CORRECTNESS.items():
            self.assertEqual(result[key], value)
        self.assertTrue({"benchmark", "baseline", "real_time", "timing"}.isdisjoint(result))
        self.assertEqual([call.args[0][-1] for call in calls.call_args_list],
                         ["smoke"] * 20 + [Path("build/cpu_test")] * 100 + list(map(str, range(100))))

    def test_invalid_timing(self):
        for value in (-1, float("nan"), float("inf"), False):
            for field in ("p50_ms", "p95_ms", "service_batch_us"):
                self.reject_sample("bench-pair", field, value)
        for mode in ("bench", "bench-pair"):
            self.reject_sample(mode, "p95_ms", 2.5)  # Below the 3 ms median.

    def test_invalid_switches(self):
        for mode in ("bench", "bench-pair"):
            for value in (float("nan"), float("inf"), 2000.5, False, True, 0.0, 4000.0):
                self.reject_sample(mode, "switches", value)
        self.reject_sample("bench", "switches", 1)
        self.reject_sample("bench-pair", "switches", 1999)

    def test_prerequisites(self):
        self.result(FileNotFoundError(), "blocked", "missing_worker", "none")
        self.result(subprocess.CalledProcessError(77, "worker"), "blocked", "host_unavailable", "none")

    def test_timeout_and_failure(self):
        self.result(subprocess.TimeoutExpired("smoke", 10), "fail", "worker_timeout", "none")

        def fail_seed(command, timeout):
            if command[-1] == "32":
                raise subprocess.CalledProcessError(1, command)
            return worker(command, timeout)

        report = self.result(fail_seed, "fail", "worker_failed", "cancellations_complete")
        self.assertEqual(report["failing_seed"], 32)


class QualificationCache(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.build = Path(scratch.name).resolve()
        self.build_id = "ps5-live-" + "b" * 64
        self.args = [self.build, self.build_id, ":".join(serialized.LIVE)]
        self.path = self.build / ".cpu-qualification/success"
        for name in (*serialized.LIVE, "ps5_rosetta_helper", "ld.lld", "ctest"):
            target = self.build / name
            target.write_bytes(self.build_id.encode() + b"\0" + name.encode())
            target.chmod(0o700)
        self.script = self.build / "src/tests/cpu/serialized.py"
        for target in (self.script, self.build / "src/tests/content/parity.py",
                       self.build / "src/tests/integration/preflight.py",
                       self.build / "CTestTestfile.cmake", self.build / "tests/CTestTestfile.cmake",
                       self.build / "fixtures/C/eboot.bin", self.build / "dependency.dylib"):
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(b"generated")
        (self.build / "CMakeCache.txt").write_text(
            f"CMAKE_HOME_DIRECTORY:INTERNAL={self.build}/src\nCMAKE_BUILD_TYPE:STRING=Release\n"
            f"PS5_SSH_BENCH:BOOL=OFF\nFIXTURE_LLVM:PATH={self.build}\n"
            f"CMAKE_CXX_COMPILER:FILEPATH={self.build}/ld.lld\n")
        self.config = dict(version="2.1.4", build="Release", compiler="clang", page_size=16384)
        self.tests = [{"name": name, "command": [str(self.build / exe)]}
                      for name, exe in zip(sorted(serialized.CONTROLS), serialized.LIVE[1:] + ("session_test",))]
        self.tests[0]["command"].append(str(self.script))

        def probe(cmd, **kwargs):
            if cmd[0] == "/usr/bin/xcrun":
                return str(self.build / "ld.lld")
            self.assertIn("--show-only=json-v1", cmd)
            return json.dumps({"tests": self.tests})

        def mock(name, **kwargs):
            context = patch(name, **kwargs)
            self.addCleanup(context.stop)
            return context.start()

        mock("serialized.__file__", new=str(self.script))
        mock("serialized.configuration", return_value=self.config)
        mock("platform.uname", return_value=("Darwin", "host", "26", "arm64"))
        mock("platform.machine", return_value="arm64")
        mock("platform.mac_ver", return_value=("26", (), ""))
        mock("shutil.which", return_value=str(self.build / "ctest"))
        mock("subprocess.check_output", side_effect=probe)
        self.deps = mock("serialized.dependencies", return_value={self.build / "dependency.dylib"})
        self.qualify = mock("serialized.qualify", return_value=dict(serialized.SUCCESS))

    def test_local_hit_standalone_and_ssh_fresh(self):
        serialized.run(self.args)
        self.assertEqual(self.path.stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.path.parent.stat().st_mode & 0o777, 0o700)
        self.assertNotIn(str(self.build), self.path.read_text())
        self.assertEqual(serialized.run(self.args)["qualification_cache"], "hit")
        self.qualify.assert_called_once()
        serialized.run([self.build])
        (self.build / "CMakeCache.txt").unlink()
        serialized.run(self.args)
        self.assertEqual(self.qualify.call_count, 3)

    def test_correctness_only_receipt(self):
        args = self.args + ["--correctness-only"]
        self.qualify.return_value = dict(serialized.CORRECTNESS)
        serialized.run(args)
        self.qualify.assert_called_once_with(self.build, correctness_only=True)
        self.assertFalse(self.path.exists())
        hit = serialized.run(args)
        self.assertEqual(hit["qualification_cache"], "hit")
        self.assertEqual(hit["last_stage"], "scheduling_complete")
        # Even if copied to the full gate's path the scoped receipt must miss.
        self.path.write_bytes(self.path.with_name("correctness-only").read_bytes())
        self.path.chmod(0o600)
        self.qualify.return_value = dict(serialized.SUCCESS)
        self.assertNotIn("qualification_cache", serialized.run(self.args))
        self.assertEqual(serialized.run(self.args)["qualification_cache"], "hit")
        self.assertEqual(serialized.run(args)["qualification_cache"], "hit")
        self.assertEqual(self.qualify.call_count, 2)
        (self.build / "dependency.dylib").write_bytes(b"changed")
        self.qualify.return_value = dict(serialized.CORRECTNESS)
        self.assertNotIn("qualification_cache", serialized.run(args))
        with self.assertRaises(SystemExit):
            serialized.run([self.build, "--correctness-only"])

    def test_exact_inputs(self):
        serialized.run(self.args)
        for name in (*serialized.LIVE, "ps5_rosetta_helper", "ctest", "ld.lld", "dependency.dylib",
                     "CTestTestfile.cmake", "tests/CTestTestfile.cmake", "fixtures/C/eboot.bin",
                     "src/tests/cpu/serialized.py", "src/tests/content/parity.py", "CMakeCache.txt"):
            with self.subTest(name=name):
                self.qualify.reset_mock()
                with (self.build / name).open("ab") as stream:
                    stream.write(b"changed")
                serialized.run(self.args)
                self.qualify.assert_called_once()
        self.config["compiler"] = "other"
        serialized.run(self.args)
        self.tests[0]["command"].append("--different")
        serialized.run(self.args)
        self.assertEqual(self.qualify.call_count, 3)
        self.deps.side_effect = ValueError("unresolved")
        self.qualify.return_value = dict(status="fail")
        self.assertEqual(serialized.run(self.args)["status"], "fail")
        self.assertFalse(self.path.exists())
        self.assertEqual(self.qualify.call_count, 4)

    def test_uncacheable_variants(self):
        for field, value in (("build", "Debug"), ("version", "other")):
            with patch.dict(self.config, {field: value}):
                serialized.run(self.args)
                self.assertFalse(self.path.exists())
        with patch.dict(os.environ, {"DYLD_LIBRARY_PATH": str(self.build)}):
            serialized.run(self.args)
            self.assertFalse(self.path.exists())
        self.assertEqual(self.qualify.call_count, 3)

    def test_incomplete_or_failed_attempt(self):
        for status in ("blocked", "fail"):
            self.qualify.return_value = dict(status=status)
            self.assertEqual(serialized.run(self.args)["status"], status)
            self.assertFalse(self.path.exists())
        self.qualify.return_value = dict(serialized.SUCCESS, controls={"cpu_control": "skipped"})
        with self.assertRaises(SystemExit):
            serialized.run(self.args)
        self.assertFalse(self.path.exists())

    def test_mismatch_never_reused(self):
        serialized.run(self.args)
        for args in ([self.build, self.build_id, "ps5_live"],
                     [self.build, "ps5-live-" + "a" * 64, self.args[2]], self.args + [self.path]):
            with self.assertRaises(SystemExit):
                serialized.run(args)
        (self.build / "cpu_test").write_bytes(b"mismatch")
        with self.assertRaises(SystemExit):
            serialized.run(self.args)
        self.qualify.assert_called_once()

    def test_mid_run_change(self):
        def changed(build):
            (build / "ps5_live").write_bytes(self.build_id.encode() + b"\0different")
            return dict(serialized.SUCCESS)

        self.qualify.side_effect = changed
        with self.assertRaises(SystemExit):
            serialized.run(self.args)
        self.assertFalse(self.path.exists())
        self.qualify.side_effect = None
        serialized.run(self.args)
        with patch("serialized.snapshot", side_effect=[json.loads(self.path.read_text())["fingerprint"],
                                                       "different"]), self.assertRaises(SystemExit):
            serialized.run(self.args)

    def test_unsafe_or_expired(self):
        serialized.run(self.args)
        self.path.write_text('{"status":"pass"}')
        serialized.run(self.args)
        os.utime(self.path, (1, 1))
        serialized.run(self.args)
        self.path.chmod(0o644)
        serialized.run(self.args)
        target = self.build / "copy"
        self.path.rename(target)
        self.path.symlink_to(target)
        serialized.run(self.args)
        self.assertFalse(self.path.is_symlink())
        self.path.parent.chmod(0o755)
        serialized.run(self.args)
        self.assertEqual(self.qualify.call_count, 6)

    def test_nested_dylibs(self):
        exe = self.build / "ps5_live"
        first = self.build / "dependency.dylib"
        second = self.build / "nested.dylib"
        second.touch()
        images = {exe: [("LC_RPATH", "@executable_path"), ("LC_LOAD_DYLIB", "@rpath/dependency.dylib")],
                  first: [("LC_LOAD_DYLIB", "@loader_path/nested.dylib")],
                  second: [("LC_LOAD_DYLIB", "/usr/lib/libSystem.B.dylib")]}

        def otool(cmd, **kwargs):
            image = cmd[-1]
            text = f"{image}:\nLoad command 0\n cmd LC_SEGMENT_64\n"
            for i, (kind, path) in enumerate(images[image], 1):
                text += f"Load command {i}\n cmd {kind}\n name {path} (offset 24)\n"
            return text

        with patch("subprocess.check_output", side_effect=otool):
            self.assertEqual(self.deps_original({exe}), {first, second})
            second.unlink()
            with self.assertRaises(FileNotFoundError):
                self.deps_original({exe})

    deps_original = staticmethod(serialized.dependencies)


if __name__ == "__main__":
    unittest.main()
