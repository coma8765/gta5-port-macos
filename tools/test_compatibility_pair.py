"""Exercise cross-revision comparisons without a game, compiler or GPU."""
import json
from pathlib import Path
from subprocess import CompletedProcess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import compatibility_pair as pair


STATIC = ("CPU_BACKEND fexcore\nARM_STATIC_OWNER admitted=1\n"
          "ARM_OWNER 0 4 2 1\nARM_NATIVE 0 120 20 98 65 8 0 1 9000\n")
CURRENT = "CPU_BACKEND native-arm64\nARM_COLD_OWNER admitted=1\n"


class CompatibilityTests(unittest.TestCase):
    def test_only_the_admitted_static_baseline_can_use_historical_counters(self):
        pair.live_log(CURRENT, 0, static_baseline=False)
        pair.live_log(CURRENT + STATIC, 0, static_baseline=True)
        with self.assertRaises(ValueError):
            pair.live_log(STATIC, 0, static_baseline=False)
        for bad in (STATIC.replace("STATIC", "COLD"), STATIC.replace("admitted=1", "admitted=0"),
                    STATIC + "ARM_STATIC_OWNER admitted=1\n", STATIC + "CPU_BACKEND fexcore\n",
                    STATIC.replace("0 4 2", "0 0 2"), STATIC.replace("20 98", "0 0"),
                    STATIC.replace("8 0 1", "8 1 1"), STATIC.replace("NATIVE 0", "NATIVE 1"),
                    STATIC.split("ARM_OWNER")[0]):
            with self.subTest(bad=bad), self.assertRaises(RuntimeError):
                pair.live_log(bad, 0, static_baseline=True)

    def compare(self, logs):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            args = SimpleNamespace(output=root, baseline=root / "base", candidate=root / "trial",
                                   animal="animal", pathless="pathless", library="lib", exporter="export")
            for build in (args.baseline, args.candidate):
                build.mkdir()
                (build / "CMakeCache.txt").write_text(
                    f"PS5_ARM_STATIC_LAUNCH:BOOL=ON\nCMAKE_HOME_DIRECTORY:INTERNAL={build}\n")

            def inventory(cmd, **kwargs):
                return json.dumps(dict(profile="exact" if cmd[-1] == "animal" else "scoped",
                                       unresolved=0, startup_issues=0, rejected_slots=0,
                                       unqualified_dependencies=0))

            def launch(cmd, *, env, stderr, **kwargs):
                build = cmd[cmd.index("--build-dir") + 1]
                self.assertEqual(cmd[2], build / "tools/arm_prebuild.py")
                self.assertEqual(env["PS5_FEX_TIMING"], "1")
                mode = cmd[cmd.index("--launch") + 1]
                self.calls.append((build.name, mode))
                stderr.write(next(logs).encode())
                if mode == "--execute-session":
                    self.assertIn("--native-arm64", cmd)
                    self.assertIn("--validate-runtime", cmd)
                    row = dict(executed=True, reason="submission_ready", command_words=8,
                               graphics_submission="graphics", retired_submissions=0, workers_started=1,
                               worker_create_errors=0, workers_exited=0, mapped_bytes=10, worker_calls=2,
                               service_count=3, guest_pc=4, return_pc=5, nid="service")
                else:
                    self.assertEqual(cmd[cmd.index(mode) + 1], "--experimental-realtime")
                    folder = cmd[cmd.index("--realtime-samples") + 1]
                    folder.mkdir()
                    for seq in (1, 21, 962, 963):
                        (folder / f"{seq}.rgba").write_bytes(b"rgba")
                    stderr.write(b'FEX_STATS {"native_instructions":10}\n')
                    row = dict(executed=True, source_unchanged=True, reason="live_frame_limit",
                               submissions_returned=1940)
                return CompletedProcess(cmd, 0, json.dumps(row).encode())

            self.calls = []
            frame = dict.fromkeys(pair.FRAME_KEYS, 1)
            frame.update(backend="metal", status="gpu_completed")
            with patch.object(pair.subprocess, "run", launch), \
                 patch.object(pair.subprocess, "check_output", inventory), \
                 patch.object(pair, "frames", return_value=[frame] * 1940):
                return pair.compare(args)

    def test_rejects_each_invalid_pathless_run_immediately(self):
        with self.assertRaisesRegex(RuntimeError, "baseline/tp.log"):
            self.compare(iter(["CPU_BACKEND fexcore\n"]))
        self.assertEqual(self.calls, [("base", "--execute-session")])
        with self.assertRaisesRegex(RuntimeError, "candidate/tp.log"):
            self.compare(iter([STATIC, STATIC]))
        self.assertEqual(self.calls, [("base", "--execute-session"), ("trial", "--execute-session")])

    def test_animal_uses_the_last_cumulative_sample_and_requires_current_candidate(self):
        historical = STATIC.replace("OWNER 0", "OWNER 1940").replace("NATIVE 0", "NATIVE 1940")
        comparison = self.compare(iter([STATIC, CURRENT, historical, CURRENT]))
        self.assertEqual(comparison["matching_samples"], 4)
        with self.assertRaisesRegex(RuntimeError, "baseline/aw.log"):
            self.compare(iter([STATIC, CURRENT, STATIC]))
        with self.assertRaisesRegex(RuntimeError, "candidate/aw.log"):
            self.compare(iter([STATIC, CURRENT, historical, historical]))


if __name__ == "__main__":
    unittest.main()
