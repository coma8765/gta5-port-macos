"""Local checks. No SSH, Metal, or private game data needed."""
import argparse
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zlib

from tools import bench_peer, ssh_bench as bench


class BenchTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def test_legacy_backends_rejected(self):
        for backend in ("both", "features", "unbatched", "batched", "blocks", "rosetta", "fexcore", "unicorn"):
            with self.subTest(backend=backend), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                bench.parse(["host", "--backend", backend])

    def test_arguments(self):
        args = bench.parse(["user@host", "--runs", "2", "--within-ms", "16.67", "--port", "2222"])
        self.assertEqual((args.runs, args.within_ms, args.port), (2, 16.67, 2222))
        for argv in (["user@host;cmd"], ["host", "--root", "../outside"], ["host", "--runs", "0"],
                     ["host", "--frames", "12"], ["host", "--within-ms", "nan"],
                     ["host", "--port", "66000"], ["host", "--frames", "1804"]):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                bench.parse(argv)

    def test_custom_runtime_argv(self):
        args = bench.parse(["host", "--custom-args=--compact-readbacks --flag 'a b; $(literal)'"])
        cmd = bench.live_command(self.root, self.root, self.root, args)
        self.assertEqual(cmd[-3:], ["--compact-readbacks", "--flag", "a b; $(literal)"])
        self.assertEqual(cmd.count("--realtime-frames"), 1)

    def test_benchmark_controls(self):
        for flags, expected in [([], "--benchmark-advance"), (["--capture-unique"], "--benchmark-record"),
                                (["--frames", "963"], None)]:
            args = bench.parse(["host", *flags])
            cmd = bench.live_command(self.root, self.root, self.root, args)
            self.assertEqual(cmd[2:4], ["--execute-launch", "--shader-library"])
            self.assertEqual([x for x in cmd if str(x).startswith("--benchmark-")],
                             [expected] if expected else [])

    def test_require_one_admitted_live_owner(self):
        selected = "CPU_BACKEND native-arm64\n"
        static = "ARM_STATIC_OWNER admitted=1\n"
        cold = "ARM_COLD_OWNER admitted=1\n"
        for owner in (static, cold):
            self.assertEqual(bench.native_log(selected + static + selected + owner)[-1], owner.strip())
        for log in (cold, selected, selected + cold + static, selected + cold.replace("1", "0"),
                    selected + static + "CPU_BACKEND fexcore\n", "CPU_BACKEND unicorn\n" + cold):
            with self.subTest(log=log), self.assertRaises(ValueError):
                bench.native_log(log)

    def test_exact_checkpoint_pairs(self):
        bench.check_samples(bench.CHECKPOINTS)
        bench.check_samples({962: bench.M1_INTRO, 963: bench.M1_MENU})
        for a, b in [(bench.M1_INTRO, bench.MENU), (bench.INTRO, bench.M1_MENU),
                     (bench.BLACK, bench.MENU), (bench.INTRO, bench.BLACK)]:
            with self.assertRaises(ValueError):
                bench.check_samples({962: a, 963: b})

    def test_custom_local_build(self):
        args = bench.parse(["host", "--prepare", "build path",
                            "--custom-build-args=-DPROFILE='a b' -- --parallel 4"])
        with patch.object(bench.subprocess, "run") as run:
            bench.build_local(args.prepare, args.custom_build_args)
        configure, build = run.call_args_list
        for flag in ("-DPS5_FEXCORE=ON", "-DPS5_FEX_CHECKED_IR=ON", "-DPS5_FEX_REPLAY=OFF"):
            self.assertIn(flag, configure.args[0])
        self.assertEqual(configure.args[0][-1], "-DPROFILE=a b")
        self.assertEqual(build.args[0], ["cmake", "--build", Path("build path"), "--target",
                                         "ps5_live", "--parallel", "4"])
        self.assertEqual(configure.kwargs, {"check": True})
        self.assertEqual(build.kwargs, {"check": True})
        self.assertIsNone(bench.parse(["host", "--prepare", "build"]).custom_build_args)

    def test_reject_incompatible_bundle_before_upload(self):
        settings = dict(CMAKE_BUILD_TYPE="Release", CMAKE_HOME_DIRECTORY=Path(bench.__file__).resolve().parents[1],
                        PS5_SSH_BENCH="ON", PS5_CPU="ON", PS5_FEXCORE="ON", PS5_FEX_CHECKED_IR="ON",
                        PS5_FEX_REPLAY="OFF")
        for key in ("PS5_CPU", "PS5_FEXCORE", "PS5_FEX_CHECKED_IR", "PS5_FEX_REPLAY"):
            for value in (None, "ON" if key == "PS5_FEX_REPLAY" else "OFF"):
                cache = dict(settings, **{key: value})
                (self.root / "CMakeCache.txt").write_text("".join(
                    f"{name}:STRING={v}\n" for name, v in cache.items() if v is not None))
                with self.subTest(key=key, value=value), patch.object(bench.subprocess, "Popen") as connect:
                    with self.assertRaisesRegex(ValueError, "checked FEX fallback"):
                        bench.client(["host", "--prepare", str(self.root)])
                    connect.assert_not_called()

    def test_invalid_custom_options(self):
        for option in ["--custom-build-args=-DTEST=ON", "--custom-args=--realtime-frames 3",
                       "--custom-args=--experimental-native-blocks", "--custom-args=--flag 'open"]:
            with self.subTest(option=option), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                bench.parse(["host", option])

    def test_shared_host_lease(self):
        other = self.root / "other-worktree"
        other.mkdir()
        path = self.root / "host.lock"
        probe = [sys.executable, "-B", "-c",
                 "import sys; sys.path.insert(0, sys.argv[1]); import ssh_bench as b; "
                 "b.HOST_LOCK=sys.argv[2]; b.host_lock().close()",
                 str(Path(bench.__file__).resolve().parent), str(path)]
        with patch.object(bench, "HOST_LOCK", path):
            with bench.host_lock() as lease:
                child = subprocess.Popen([sys.executable, "-B", "-c", "input()"],
                                         stdin=subprocess.PIPE, cwd=other, pass_fds=(lease.fileno(),))
            with child:
                try:
                    result = subprocess.run(probe, cwd=other, capture_output=True)
                    self.assertEqual(result.returncode, 75, result.stderr)
                    self.assertIn(b"BUSY", result.stderr)
                finally:
                    child.communicate(b"done\n", timeout=5)
            subprocess.run(probe, cwd=other, check=True)

    def test_parallel_peers_exclude_benchmark(self):
        path = self.root / "host.lock"
        with patch.object(bench, "HOST_LOCK", path):
            with bench.host_lock(shared=True), bench.host_lock(shared=True):
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as err:
                    bench.host_lock()
                self.assertEqual(err.exception.code, bench.BUSY)
            with bench.host_lock():
                with patch.object(subprocess, "run") as launch, contextlib.redirect_stderr(io.StringIO()):
                    for wait in ("0", "0.01"):
                        with self.assertRaises(SystemExit) as err:
                            bench_peer.main(["--wait", wait, "--", "unused"])
                        self.assertEqual(err.exception.code, bench.BUSY)
                    launch.assert_not_called()

    def test_peer_wait_and_inherit(self):
        path = self.root / "host.lock"
        # The child independently checks the inherited descriptor against
        # the on-disk inode. It also verifies literal argv and exit status.
        probe = """import os, sys
assert sys.argv[2:] == ['--flag', 'a b; $(literal)']
for fd in range(3, 1024):
    try:
        info = os.fstat(fd)
    except OSError:
        continue
    if os.path.samestat(info, os.stat(sys.argv[1])):
        sys.exit(17)
sys.exit(1)
"""
        with patch.object(bench, "HOST_LOCK", path), bench.host_lock() as lease:
            with patch.object(bench.time, "monotonic", side_effect=[0, 4.9, 5.1]), \
                    patch.object(bench.time, "sleep", side_effect=lambda _: lease.close()) as pause:
                status = bench_peer.main(["--wait", "5", "--", sys.executable, "-B", "-c",
                                          probe, str(path), "--flag", "a b; $(literal)"])
            pause.assert_called_once()
            self.assertEqual(status, 17)
            bench.host_lock().close()

    def test_peer_rejects_replaced_lock(self):
        path = self.root / "host.lock"
        with patch.object(bench, "HOST_LOCK", path), bench.host_lock() as lease:
            def replace(_):
                path.rename(self.root / "stale")
                path.touch(mode=0o600)
                lease.close()

            with patch.object(bench.time, "sleep", side_effect=replace), patch.object(subprocess, "run") as launch:
                with self.assertRaisesRegex(ValueError, "lock replaced"):
                    bench_peer.main(["--wait", "1", "--", "unused"])
                launch.assert_not_called()

    def test_peer_validation(self):
        path = self.root / "host.lock"
        with patch.object(bench, "HOST_LOCK", path), patch.object(subprocess, "run") as launch:
            for args in ([], ["--"], ["--wait=-1", "unused"], ["--wait=nan", "unused"],
                         ["--wait=inf", "unused"]):
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as err:
                    bench_peer.main(args)
                self.assertEqual(err.exception.code, 2)
            path.symlink_to(self.root / "elsewhere")
            with self.assertRaises(OSError):
                bench_peer.main(["--", "unused"])
            launch.assert_not_called()

    def test_lock_rejects_symlink(self):
        path = self.root / "host.lock"
        target = self.root / "elsewhere"
        target.write_text("untouched")
        path.symlink_to(target)
        with patch.object(bench, "HOST_LOCK", path), self.assertRaises(OSError):
            bench.host_lock()
        self.assertEqual(target.read_text(), "untouched")

    def test_busy(self):
        with bench.acquire(self.root) as lock:
            print("first-job", file=lock, flush=True)
            err = io.StringIO()
            with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as e:
                bench.acquire(self.root)
            self.assertEqual(e.exception.code, 75)
            self.assertIn("first-job", err.getvalue())
        with bench.acquire(self.root):
            pass

    def test_receive_preserves_installed_data(self):
        def archive(name):
            buf = io.BytesIO()
            with tarfile.open(fileobj=buf, mode="w:gz") as tar:
                member = tarfile.TarInfo(name)
                member.size = 3
                tar.addfile(member, io.BytesIO(b"abc"))
            buf.seek(0)
            return buf

        bench.receive(self.root, archive("input.ffpfsc"))
        with self.assertRaises(ValueError):
            bench.receive(self.root, archive("input.ffpfsc"))
        self.assertEqual((self.root / "input.ffpfsc").read_bytes(), b"abc")
        with self.assertRaises(ValueError):
            bench.receive(self.root, archive("runner/../escape"))

    def test_seed_and_relocate(self):
        shaders = self.root / "source"
        package = shaders / "one"
        (package / "export").mkdir(parents=True)
        (package / "pack").mkdir()
        for filename in ("frame.ps5s", "export/frame.json", "pack/pack.json", "pack/private.log"):
            (package / filename).write_bytes(b"test")
        bench.save(shaders / "index.json", dict(version=2, sources=[dict(frame_directory=str(package))]))
        image = self.root / "image"
        image.write_bytes(b"fixture")
        staged = self.root / "stage"
        staged.mkdir()
        args = argparse.Namespace(prepare=None, image=image, shaders=shaders)
        bench.stage_inputs(args, staged)
        (staged / "runner").mkdir()
        (staged / "runner/CTestTestfile.cmake").write_text("${CMAKE_CURRENT_LIST_DIR}/cpu_test")
        stream = io.BytesIO()
        with tarfile.open(fileobj=stream, mode="w:gz") as tar:
            for f in staged.rglob("*"):
                if f.is_file():
                    tar.add(f, str(f.relative_to(staged)))
        stream.seek(0)
        remote = self.root / "server"
        remote.mkdir()
        bench.receive(remote, stream)
        source = json.loads((remote / "shaders/index.json").read_text())["sources"][0]
        self.assertEqual(source["frame_directory"], str(remote / "shaders/0"))
        self.assertTrue((remote / "shaders/0/export/frame.json").exists())
        self.assertFalse((remote / "shaders/0/pack/private.log").exists())
        self.assertEqual((remote / "input.ffpfsc").read_bytes(), b"fixture")
        build = (remote / "ssh-current").resolve()
        self.assertEqual((build / "CTestTestfile.cmake").read_text(), str(build / "cpu_test"))

    def test_concurrent_runner_sample(self):
        rows = ("  73 97.1 /build/ps5_live\n"
                "  74  3.0 /other build/ps5_live\n"
                "  75  1.0 ps5_live_helper\n"
                "  76  2.5 ps5_live")
        with patch.object(bench, "output", return_value=rows):
            sample = bench.sample_load(73)
        self.assertEqual(sample["other_runners"], 2)
        self.assertEqual(sample["other_cpu"], 6.5)
        self.assertNotIn("other build", json.dumps(sample))
        with patch.object(bench, "output", return_value="73 95.0 ps5_live"):
            self.assertEqual(bench.sample_load(73)["other_runners"], 0)

    def test_busy_without_lock(self):
        with patch.object(bench, "output", side_effect=["arm64", "AC Power", "lowpowermode 0"]), \
                patch.object(bench.shutil, "disk_usage", return_value=argparse.Namespace(free=9 * 1024**3)), \
                patch.object(bench.subprocess, "run", return_value=argparse.Namespace(returncode=0)), \
                contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
            bench.preflight()
        self.assertEqual(error.exception.code, 75)

    def test_png_dedup_all_frames(self):
        samples = self.root / "samples"
        samples.mkdir()
        pixels = b"\x11\x22\x33\xff" * 2
        (samples / "1.rgba").write_bytes(pixels)
        for i, raw in enumerate([pixels, bytes(8), pixels], 2):
            folder = self.root / "observations" / str(i)
            folder.mkdir(parents=True)
            (folder / "selected-flip.rgba").write_bytes(raw)
        self.assertEqual(bench.unique_pngs(self.root, 2, 1), 2)
        folder = self.root / "unique"
        self.assertEqual(sorted(f.name for f in folder.glob("*.png")), ["000001.png", "000003.png"])
        data = (folder / "000001.png").read_bytes()
        self.assertEqual(data[:8], b"\x89PNG\r\n\x1a\n")
        n = struct.unpack(">I", data[33:37])[0]
        self.assertEqual(zlib.decompress(data[41:41+n]), b"\0" + pixels)

    def test_score_checks_clock_and_ownership(self):
        args = argparse.Namespace(warmup=1, frames=3, within_ms=20, capture_unique=False)
        frames = []
        for i, ms in enumerate([1, 21, 61], 1):
            t = ms * 1_000_000
            frames.append(dict(sequence=i, ticket=i, slot=i % 2, queue=1, gpu_us=100*i, unicorn_us=200*i, origin="live",
                               backend="metal", status="gpu_completed", output_reused=False, clock="monotonic",
                               resume_ns=t-2000, submit_ns=t-1800, gpu_commit_ns=t-1500, gpu_complete_ns=t-500,
                               retire_ns=t-100, guest_ret_ns=t, nonblack_pixels=0))
        bench.save(self.root / "stdout.log", dict(executed=True, source_unchanged=True, submissions_returned=3,
                                                reason="live_frame_limit"))
        (self.root / "samples").mkdir()
        (self.root / "samples/1.rgba").write_bytes(b"test")

        def score(extra=""):
            rows = ["CPU_BACKEND native-arm64", "ARM_COLD_OWNER admitted=1"]
            rows.extend("RT_FRAME " + json.dumps(f) for f in frames)
            (self.root / "stderr.log").write_text("\n".join(rows + [extra]))
            return bench.score(self.root, args)

        with patch.object(bench, "CHECKPOINTS", {1: hashlib.sha256(b"test").hexdigest()}):
            w = score()["windows"]["warm"]
            self.assertEqual((w["mean_ms"], w["p95_ms"], w["within_count"]), (30, 40, 1))
            with contextlib.redirect_stdout(io.StringIO()) as warning:
                concurrent = bench.score(self.root, args, peak_peers=2)
            self.assertIn("concurrent timing", warning.getvalue())
            self.assertEqual(concurrent["windows"]["warm"], w)
            self.assertEqual(json.loads((self.root / "summary.json").read_text())["peak_other_runners"], 2)
            for f in frames:
                f["worker_optimizations"] = True
            score()
            args.custom_args = ["--no-worker-optimizations"]
            with self.assertRaisesRegex(ValueError, "wrong realtime worker mode"):
                score()
            for f in frames:
                f["worker_optimizations"] = False
            score()
            for f in frames:
                del f["worker_optimizations"]
            del args.custom_args
            self.assertAlmostEqual(w["fps"], 1000 / 30)
            self.assertEqual(w["phases"]["unicorn"]["p95_ms"], 0.6)
            self.assertEqual(w["phases"]["gpu"]["p95_ms"], 0.3)
            for f in frames:
                f["join_ns"] = f["submit_ns"]
            original = frames[0].copy()
            frames[0].update(guest_ret_ns=999000, join_ns=999200, cross_frame=True)
            with self.assertRaisesRegex(ValueError, "deferred"):
                score()
            args.custom_args = ["--cross-frame"]
            join = frames[0].pop("join_ns")
            with self.assertRaisesRegex(ValueError, "invalid GPU join"):
                score()
            frames[0]["join_ns"] = join
            for f in frames:
                f["frame_lag"] = 1
            args.custom_args = []
            self.assertEqual(score()["frame_lag"], 1)
            args.custom_args = ["--experimental-frame-lag=0"]
            with self.assertRaisesRegex(ValueError, "wrong frame lag"):
                score()
            args.custom_args = ["--experimental-frame-lag=1"]
            async_result = score()
            for f in frames:
                del f["frame_lag"]
            args.custom_args = ["--cross-frame"]
            self.assertEqual(async_result["cross_frame_count"], 1)
            self.assertAlmostEqual(async_result["windows"]["warm"]["mean_ms"], 30.00005)
            self.assertAlmostEqual(bench.window(frames, 2, 3, 20)["phases"]["cross_frame_in_flight"]["mean_ms"], 0)
            frames[1].update(cross_frame=True, guest_ret_ns=20998900, join_ns=20999200)
            self.assertAlmostEqual(score()["windows"]["warm"]["phases"]["cross_frame_in_flight"]["mean_ms"], .00015)
            frames[1].update(cross_frame=False, guest_ret_ns=21000000, join_ns=frames[1]["submit_ns"])
            frames[0]["retire_ns"] = frames[1]["submit_ns"] + 1
            with self.assertRaisesRegex(ValueError, "unordered"):
                score()
            frames[0] = original
            with self.assertRaisesRegex(ValueError, "no cross-frame"):
                score()
            args.custom_args = ["--experimental-frame-lag=0"]
            for f in frames:
                f["frame_lag"] = 0
            self.assertEqual(score()["cross_frame_count"], 0)
            for f in frames:
                del f["frame_lag"]
            args.custom_args = []
            for marker in ("FEX_REPLAY 1", "FEX_COVERAGE 1", "ARM_PC_SAMPLE enabled"):
                with self.assertRaisesRegex(ValueError, "diagnostic execution is unscored"):
                    score(marker)
            for key, value in [("output_reused", True), ("ticket", 1), ("sequence", 3), ("resume_ns", 0)]:
                original = frames[1][key]
                frames[1][key] = value
                with self.subTest(key=key), self.assertRaises(ValueError):
                    score()
                frames[1][key] = original
            for f in frames:
                f.update(gpu_split=True, prefix_encode_us=30, gpu_overlap_us=20, encode_us=40)
            self.assertEqual(score()["gpu_split_frames"], 3)
            frames[1]["gpu_overlap_us"] = 31
            with self.assertRaisesRegex(ValueError, "asynchronous"):
                score()
            frames[1]["gpu_overlap_us"] = 20
            args.custom_args = ["--sync-gpu"]
            with self.assertRaisesRegex(ValueError, "asynchronous"):
                score()
            for f in frames:
                f.update(gpu_split=False, prefix_encode_us=0, gpu_overlap_us=0)
            self.assertEqual(score()["gpu_split_frames"], 0)
            (self.root / "samples/1.rgba").write_bytes(b"wrong")
            with self.assertRaises(ValueError):
                score()


if __name__ == "__main__":
    unittest.main()
