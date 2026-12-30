"""Exercise the restart driver with generated reports and pixels."""
import argparse
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from session_matrix import check_menu_input, evidence, launch, main, references, session_seconds


INDEXED_TOOLS = {"--indexed-first-draw": "PS5_INDEXED_FIRST_DRAW",
                 "--indexed-spirv-val": "PS5_INDEXED_SPIRV_VAL",
                 "--indexed-translate-stage": "PS5_INDEXED_TRANSLATE_STAGE"}


def menu_events(down=10, down_release=10, cross=20, cross_release=29):
    return [dict(button="down", event="press", surface=down),
            dict(button="down", event="release", surface=down_release),
            dict(button="cross", event="press", surface=cross),
            dict(button="cross", event="release", surface=cross_release)]


def report(warm=False, blocks=5, charges=17, sequence=30):
    summary = dict(status="pass", reason="ok", correctness_only=True)
    if warm:
        summary.update(qualification_cache="hit")
    # A qualification engine cannot prove guest execution.
    return ("CPU_BACKEND native-arm64\nARM_NATIVE 30 8 3 19 7 1 0 15 99\n" +
            json.dumps(summary, indent=2) + "\nCPU_BACKEND native-arm64\n" +
            f"ARM_NATIVE {sequence} 8 3 {charges} {blocks} 1 0 27 98\n")


class MatrixTests(unittest.TestCase):
    def test_final_engine(self):
        for log in (report(True), report(blocks=0), report(charges=0), report(sequence=29),
                    report() + "CPU_BACKEND unicorn\n", report().split("{")[0]):
            with self.subTest(log=log), self.assertRaises(RuntimeError):
                evidence(log, False, 30)
        with self.assertRaises(RuntimeError):
            evidence(report(), True, 30)

    def test_menu_input(self):
        targets = (1, 3, 5)
        events = menu_events(1, 2, 3, 4)
        check_menu_input(dict(menu_deliveries=4, menu_events=events), targets)
        check_menu_input(dict(menu_deliveries=4, menu_events=menu_events(2, 2, 3, 3)), targets)
        with self.assertRaises(RuntimeError):
            check_menu_input(dict(menu_deliveries=4.0, menu_events=events), targets)
        for bad in (None, {}, events[:-1], events + events[:1], [None, *events[1:]],
                    [dict(button="down", event="press"), *events[1:]],
                    [dict(events[0], extra=0), *events[1:]],
                    [dict(events[0], button="cross"), *events[1:]],
                    [dict(events[0], event="release"), *events[1:]],
                    menu_events(True, 2, 3, 4), menu_events(1, 2.0, 3, 4), menu_events(1, 2, "3", 4),
                    menu_events(0, 2, 3, 4), menu_events(2, 1, 3, 4), menu_events(1, 3, 3, 4),
                    menu_events(1, 2, 2, 4), menu_events(1, 2, 4, 3), menu_events(1, 2, 3, 5)):
            with self.subTest(events=bad), self.assertRaises(RuntimeError):
                check_menu_input(dict(menu_deliveries=4, menu_events=bad), targets)

    def test_exact_menu_readbacks(self):
        # Two tiny selection positions with identical color histograms, plus
        # a separate panel. Missing one marker must fail even in a large image.
        def frame(*lit, background=0):
            rgb = bytearray([background]) * (96 * 54 * 3)
            for x, y in lit:
                offset = 3 * (96 * y + x)
                rgb[offset:offset+3] = bytes([255, 255, 255])
            return b"P6\n96 54\n255\n" + rgb

        labels = ((49, 45), (50, 45), (49, 47), (50, 47))
        menu = frame(*labels, (47, 45))
        navigation = frame(*labels, (47, 47))
        confirmation = frame((42, 20), (43, 20), (44, 20))
        samples = (menu, navigation, confirmation)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, pixels in zip(("menu", "navigation", "confirmation"), samples):
                (root / (name + ".ppm")).write_bytes(pixels)
            expected = references(root)
            result = dict(executed=True, reason="menu_probe_complete", menu_deliveries=4,
                          specialized_attempts=0, worker_create_errors=0, cpu_feedback_draws=0,
                          feedback_dispatches=0, shared_feedback_draws=0, indexed_flips=30,
                          shared_indexed_flips=30, automatic_dispatches=0, automatic_flips=0,
                          chain_dispatches=0, chain_flips=0)

            def probe(name, frames):
                def run(command, *, env, stderr, **kwargs):
                    stderr.write(report().encode())
                    for number, pixels in zip((10, 20, 30), frames):
                        (Path(env["PS5_SCOPED_READBACK_DIR"]) / f"flip-{number}.ppm").write_bytes(pixels)
                    return subprocess.CompletedProcess(command, 0, json.dumps(result).encode())

                with patch("session_matrix.subprocess.run", run):
                    launch(root, root, root, (10, 20, 30), expected, root / name, False,
                           required_flips="shared_indexed_flips")

            with self.assertRaisesRegex(RuntimeError, "missing or invalid menu events"):
                probe("missing_events", samples)
            result["menu_events"] = menu_events()
            probe("exact", samples)
            # Keep the reference set fixed. Neither input delivery nor a
            # visually plausible near-match can substitute for exact pixels.
            for name, index, pixels, reason in (
                ("loading", 0, frame((91, 49), (92, 50)), "unexpected image at flip 10"),
                ("solid", 1, frame(background=123), "solid menu image"),
                ("unchanged", 1, menu, "unexpected image at flip 20"),
                ("animation_only", 1, frame(*labels, (47, 45), (0, 0)), "unexpected image at flip 20"),
                ("animated_selection", 1, frame(*labels, (47, 47), (0, 0)), "unexpected image at flip 20"),
                ("no_confirmation", 2, navigation, "unexpected image at flip 30"),
            ):
                frames = list(samples)
                frames[index] = pixels
                with self.subTest(name=name), self.assertRaisesRegex(RuntimeError, reason):
                    probe(name, frames)

            # Valid input receipts and three distinct, nonuniform frames can
            # still show no interaction. Keep the reviewed samples fixed.
            for name, second, third, failed_flip in (
                ("background_motion", frame(*labels, (47, 45), (1, 1)),
                 frame(*labels, (47, 45), (2, 1)), 20),
                ("marker_drift", frame(*labels, (46, 45)), confirmation, 20),
                ("both_rows_marked", frame(*labels, (47, 45), (47, 47)), confirmation, 20),
                ("marker_disappeared", frame(*labels), confirmation, 20),
                ("background_after_cross", navigation, frame(*labels, (47, 47), (2, 1)), 30),
                ("highlight_returned", navigation, frame(*labels, (47, 45), (2, 1)), 30),
                # Same lit pixel count and same number of changed pixels
                # from navigation as the expected submenu.
                ("loading_after_cross", navigation, frame((91, 49), (92, 50), (91, 51)), 30),
                ("wrong_submenu", navigation, frame((42, 21), (43, 21), (44, 21)), 30),
                ("submenu_over_menu", navigation,
                 frame(*labels, (47, 47), (42, 20), (43, 20), (44, 20)), 30),
            ):
                frames = (menu, second, third)
                with self.subTest(name=name):
                    self.assertEqual(len(set(frames)), 3)
                    with self.assertRaisesRegex(RuntimeError, f"unexpected image at flip {failed_flip}"):
                        probe(name, frames)

    def test_first_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for index, (reason, expected) in enumerate((
                    ("unsupported_indexed_compute", "unsupported_indexed_compute"),
                    ("/local/private/path", "invalid_reason"))):
                result = subprocess.CompletedProcess([], 1, json.dumps(dict(reason=reason)).encode())
                with patch("session_matrix.subprocess.run", return_value=result), \
                        self.assertRaisesRegex(RuntimeError, f"session {index} stopped with {expected}"):
                    launch(root, root, root, (10, 20, 30), (), root / str(index), False,
                           required_flips="automatic_flips")

    def test_report_requires_clean_exit(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            def probe(name):
                launch(root, root, root, (10, 20, 30), (), root / name, False,
                       required_flips="automatic_flips", seconds=1)

            complete = json.dumps(dict(executed=True, reason="menu_probe_complete")).encode()
            timeout = subprocess.TimeoutExpired(["ps5_live"], 301, output=complete)
            with patch("session_matrix.subprocess.run", side_effect=timeout), \
                    self.assertRaises(subprocess.TimeoutExpired):
                probe("timeout")
            for reason, code in (("menu_probe_complete", 1), ("deadline", 0)):
                data = json.dumps(dict(executed=True, reason=reason)).encode()
                result = subprocess.CompletedProcess([], code, data)
                with patch("session_matrix.subprocess.run", return_value=result), \
                        self.assertRaisesRegex(RuntimeError, f"stopped with {reason}"):
                    probe(reason)

    def test_seconds(self):
        self.assertEqual(session_seconds("1"), 1)
        self.assertEqual(session_seconds("5400"), 5400)
        for bad in ("", "0", "01", "5401", "-1", "+1", "1.5", "1s", "1 ", "9" * 50):
            with self.subTest(value=bad), self.assertRaises(argparse.ArgumentTypeError):
                session_seconds(bad)

    def test_restart(self):
        self.check_restart(False)

    def test_restart_with_exporter(self):
        self.check_restart(True)

    def test_restart_with_indexed_tools(self):
        for extended in (False, True):
            with self.subTest(exporter=extended):
                self.check_restart(extended, with_compiler=True)

    def test_long_probe(self):
        self.check_restart(False, 5400)

    def check_invalid_indexed_tools(self, args, build, tools):
        def reject(values):
            options = [item for name, value in values.items() for item in (name, str(value))]
            with self.subTest(options=options), patch("session_matrix.subprocess.run") as run, \
                    patch("sys.stderr", new_callable=io.StringIO) as err:
                with self.assertRaises(SystemExit) as exc:
                    main(args + options)
                self.assertEqual(exc.exception.code, 2)
                self.assertNotIn(build.name, err.getvalue())
                run.assert_not_called()
                self.assertFalse((build / "results").exists())

        invalid = build / "not executable"
        invalid.touch()
        dangling = build / "dangling"
        dangling.symlink_to(build / "missing")
        for flag, path in tools.items():
            reject({flag: path})
            reject({k: v for k, v in tools.items() if k != flag})
            for bad in ("", os.path.relpath(path), build / "missing", dangling, build, invalid):
                reject({**tools, flag: bad})

    @patch.dict(os.environ, {**dict.fromkeys(INDEXED_TOOLS.values(), "ambient"),
                             "PS5_SCOPED_READBACK_DIR": "ambient", "PS5_OTHER": "ambient",
                             "DYLD_INSERT_LIBRARIES": "ambient", "KEEP_ME": "kept"})
    def check_restart(self, extended, seconds=1800, with_compiler=False):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            cache = build / ".cpu-qualification"
            args = ["--build", tmp, "--shader-library", tmp, "--output", str(build / "results")]
            if seconds != 1800:
                args.extend(["--session-seconds", str(seconds)])
            samples = ("menu.ppm", "navigation.ppm", "confirmation.ppm")
            for guest, offset in (("animal", 1), ("pathless", 10)):
                root = build / guest
                root.mkdir()
                for i, name in enumerate(samples):
                    (root / name).write_bytes(b"P6\n2 1\n255\n" + bytes(5) + bytes([offset + i]))
                args.extend(["--" + guest, str(root), "--" + guest + "-reference", str(root),
                             "--" + guest + "-flips", "10,20,30"])
            exporter = build / "trusted exporter"
            if extended:
                for bad in (exporter, root / samples[0]):
                    with self.assertRaisesRegex(RuntimeError, "expected a shader exporter directory"):
                        main(args + ["--shader-exporter", str(bad)])
                    self.assertFalse((build / "results").exists())
                exporter.mkdir()
                args.extend(["--shader-exporter", str(exporter)])
            indexed_env = {}
            if with_compiler:
                tools = {}
                for flag, key in INDEXED_TOOLS.items():
                    executable = build / ("trusted " + key)
                    executable.touch()
                    executable.chmod(0o700)
                    indexed_env[key] = str(executable.resolve())
                    tools[flag] = build / key
                    tools[flag].symlink_to(executable)
                self.check_invalid_indexed_tools(args, build, tools)
                for flag, path in tools.items():
                    args.extend([flag, str(path)])
            requests = set()
            runs = []

            result = dict(executed=True, reason="menu_probe_complete", menu_deliveries=4, menu_events=menu_events(),
                          specialized_attempts=0, worker_create_errors=0, cpu_feedback_draws=0,
                          feedback_dispatches=7, shared_feedback_draws=7)

            def run(command, *, env, stderr, **kwargs):
                self.assertEqual(env["KEEP_ME"], "kept")
                self.assertEqual({k: v for k, v in env.items() if k.startswith(("PS5_", "DYLD_"))},
                                 dict(indexed_env, PS5_SCOPED_READBACK_DIR=str(Path(stderr.name).parent.resolve())))
                if with_compiler and not runs:
                    # Subsequent launches must reuse the resolved paths.
                    for link in tools.values():
                        link.unlink()
                live, source, mode, option, targets = command[:5]
                self.assertEqual((live, mode, option, targets),
                                 (build / "ps5_live", "--execute-session", "--menu-probe-flips", "10,20,30"))
                self.assertEqual(command[5:7], ["--shader-library", build])
                self.assertEqual(kwargs["timeout"], seconds + 300)
                tail = ["--validate-runtime", "--extended-mappings", "--scoped-seconds", str(seconds)]
                if extended:
                    directory = Path(env["PS5_SCOPED_READBACK_DIR"])
                    self.assertEqual(directory.stat().st_mode & 0o077, 0)
                    path = directory / "shader-requests"
                    self.assertNotIn(path, requests)
                    requests.add(path)
                    tail.extend(["--shader-requests", path, "--shader-exporter", exporter.resolve()])
                    path.mkdir(mode=0o700)
                self.assertEqual(command[7:], tail)
                runs.append(source.name)
                stderr.write(report(cache.exists()).encode())
                cache.mkdir(exist_ok=True)
                for i, name in enumerate(samples, 1):
                    out = Path(env["PS5_SCOPED_READBACK_DIR"]) / f"flip-{10*i}.ppm"
                    out.write_bytes((source / name).read_bytes())
                indexed = 3 if source.name == "pathless" else 0
                auto = 0 if indexed else 3
                info = dict(indexed_flips=indexed, shared_indexed_flips=indexed,
                            automatic_flips=auto, automatic_dispatches=auto, chain_dispatches=2, chain_flips=2)
                info.update(result)
                return subprocess.CompletedProcess(command, 0, json.dumps(info).encode())

            with patch("session_matrix.subprocess.run", run):
                main(args)
            self.assertEqual(runs, ["animal", "pathless", "animal"] * 2)
            self.assertEqual(len(requests), 6 if extended else 0)
            expected = references(root)
            options = dict(seconds=seconds, shader_exporter=exporter.resolve() if extended else None,
                           indexed_tools=tuple(indexed_env.values()) if with_compiler else None)
            # Completed shared feedback alone cannot satisfy the indexed test slot.
            with patch("session_matrix.subprocess.run", run), \
                    patch.dict(result, indexed_flips=0, shared_indexed_flips=0), \
                    self.assertRaisesRegex(RuntimeError, "no presentation via shared_indexed_flips"):
                launch(build / "ps5_live", build, root, (10, 20, 30), expected, build / "zero",
                       True, required_flips="shared_indexed_flips", **options)
            # Chain and indexed flips are not automatic Metal execution.
            with patch("session_matrix.subprocess.run", run), \
                    self.assertRaisesRegex(RuntimeError, "no presentation via automatic_flips"):
                launch(build / "ps5_live", build, root, (10, 20, 30), expected, build / "no_auto",
                       True, required_flips="automatic_flips", **options)
            for key, value in (("indexed_flips", 4), ("specialized_attempts", 1), ("menu_deliveries", 3),
                               ("chain_flips", 3), ("automatic_dispatches", 1),
                               ("cpu_feedback_draws", 1), ("shared_feedback_draws", -1), ("feedback_dispatches", 8),
                               ("shared_indexed_flips", 0), ("reason", "unsupported_indexed_compute"),
                               ("reason", "submission_ready"), ("worker_create_errors", 1)):
                with self.subTest(key=key), patch.dict(result, {key: value}), \
                        patch("session_matrix.subprocess.run", run), self.assertRaises(RuntimeError):
                    launch(build / "ps5_live", build, root, (10, 20, 30), expected, build / (key + str(value)),
                           True, required_flips="shared_indexed_flips", **options)
            with patch("session_matrix.subprocess.run", run), self.assertRaises(RuntimeError):
                launch(build / "ps5_live", build, root, (10, 20, 30), expected[::-1], build / "wrong", True,
                       required_flips="shared_indexed_flips", **options)
            for bad in (b"P6\n2 1\n255\n" + bytes(6), b"P6\n2 1\n255\n" + bytes(5),
                        (root / samples[0]).read_bytes()):
                (root / samples[2]).write_bytes(bad)
                with self.assertRaises(RuntimeError):
                    references(root)


if __name__ == "__main__":
    unittest.main()
