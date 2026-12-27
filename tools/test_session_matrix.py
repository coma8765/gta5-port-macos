"""Exercise the restart driver with generated reports and pixels."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from session_matrix import evidence, launch, main, references


def report(warm=False, blocks=5, charges=17, sequence=30):
    summary = dict(status="pass", reason="ok", correctness_only=True)
    if warm:
        summary.update(qualification_cache="hit")
    # A qualification engine cannot prove guest execution.
    return ("CPU_BACKEND fexcore\nARM_NATIVE 30 8 3 19 7 1 0 15 99\n" +
            json.dumps(summary, indent=2) + "\nCPU_BACKEND fexcore\n" +
            f"ARM_NATIVE {sequence} 8 3 {charges} {blocks} 1 0 27 98\n")


class MatrixTests(unittest.TestCase):
    def test_final_engine(self):
        for log in (report(True), report(blocks=0), report(charges=0), report(sequence=29),
                    report() + "CPU_BACKEND unicorn\n", report().split("{")[0]):
            with self.subTest(log=log), self.assertRaises(RuntimeError):
                evidence(log, False, 30)
        with self.assertRaises(RuntimeError):
            evidence(report(), True, 30)

    def test_restart(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            cache = build / ".cpu-qualification"
            args = ["--build", tmp, "--shader-library", tmp, "--output", str(build / "results")]
            samples = ("menu.ppm", "navigation.ppm", "confirmation.ppm")
            for guest, offset in (("animal", 1), ("pathless", 10)):
                root = build / guest
                root.mkdir()
                for i, name in enumerate(samples):
                    (root / name).write_bytes(b"P6\n2 1\n255\n" + bytes(5) + bytes([offset + i]))
                args.extend(["--" + guest, str(root), "--" + guest + "-reference", str(root),
                             "--" + guest + "-flips", "10,20,30"])
            runs = []

            result = dict(executed=True, reason="menu_probe_complete", menu_deliveries=4,
                          specialized_attempts=0, worker_create_errors=0)

            def run(command, *, env, stderr, **kwargs):
                live, source, mode, option, targets = command[:5]
                self.assertEqual((live, mode, option, targets),
                                 (build / "ps5_live", "--execute-session", "--menu-probe-flips", "10,20,30"))
                self.assertEqual(command[5:7], ["--shader-library", build])
                runs.append(source.name)
                stderr.write(report(cache.exists()).encode())
                cache.mkdir(exist_ok=True)
                for i, name in enumerate(samples, 1):
                    out = Path(env["PS5_SCOPED_READBACK_DIR"]) / f"flip-{10*i}.ppm"
                    out.write_bytes((source / name).read_bytes())
                indexed = 3 if source.name == "pathless" else 0
                info = dict(indexed_flips=indexed, shared_indexed_flips=indexed)
                info.update(result)
                return subprocess.CompletedProcess(command, 0, json.dumps(info).encode())

            with patch("session_matrix.subprocess.run", run):
                main(args)
            self.assertEqual(runs, ["animal", "pathless", "animal"] * 2)
            expected = references(root)
            for key, value in (("indexed_flips", 4), ("specialized_attempts", 1), ("menu_deliveries", 3),
                               ("shared_indexed_flips", 0), ("reason", "unsupported_indexed_compute"),
                               ("reason", "submission_ready"), ("worker_create_errors", 1)):
                with self.subTest(key=key), patch.dict(result, {key: value}), \
                        patch("session_matrix.subprocess.run", run), self.assertRaises(RuntimeError):
                    launch(build / "ps5_live", build, root, (10, 20, 30), expected, build / (key + str(value)), True)
            with patch("session_matrix.subprocess.run", run), self.assertRaises(RuntimeError):
                launch(build / "ps5_live", build, root, (10, 20, 30), expected[::-1], build / "wrong", True)
            for bad in (b"P6\n2 1\n255\n" + bytes(6), b"P6\n2 1\n255\n" + bytes(5),
                        (root / samples[0]).read_bytes()):
                (root / samples[2]).write_bytes(bad)
                with self.assertRaises(RuntimeError):
                    references(root)


if __name__ == "__main__":
    unittest.main()
