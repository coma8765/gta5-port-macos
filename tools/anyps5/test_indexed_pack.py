import contextlib
import hashlib
import io
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import indexed_pack


class IndexedPack(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.capture = self.root / "saved ; capture.ps5s"
        self.capture.write_bytes(b"generated capture")
        self.output = self.root / "new pack"
        self.sha = hashlib.sha256(self.capture.read_bytes()).hexdigest()
        tool = str(Path(sys.executable).absolute())
        self.argv = [str(self.capture), str(self.output), "--sha256", self.sha, "--count", "2",
                     "--first-draw", tool, "--spirv-val", tool, "--translate-stage", tool]
        self.calls = []
        self.ranges = None
        self.bad_draw = {}
        self.fault = ""
        mock = patch.object(indexed_pack.subprocess, "run", side_effect=self.tool)
        self.addCleanup(mock.stop)
        mock.start()

    def stream(self):
        self.ranges = self.root / "saved ; ranges.bin"
        self.ranges.write_bytes(b"ranges\x00\xff")
        frame, ranges = self.capture.read_bytes(), self.ranges.read_bytes()
        self.sha = hashlib.sha256(b"PS5I1" + struct.pack("<Q", len(frame)) + frame +
                                  struct.pack("<Q", len(ranges)) + ranges).hexdigest()
        self.argv[self.argv.index("--sha256") + 1] = self.sha
        self.argv.extend(["--ranges", str(self.ranges)])

    def tool(self, cmd, *, cwd, env, stdin, check):
        self.assertTrue(check)
        self.assertEqual(stdin, subprocess.DEVNULL)
        self.assertEqual(env["ANYPS5_NO_SHADER_CACHE"], "1")
        self.assertEqual(cwd.stat().st_mode & 0o777, 0o700)
        self.assertFalse(self.output.exists())
        if cmd[1] in ("--indexed-pair", "--indexed-stream-pair"):
            if self.ranges is None:
                _, flag, snapshot, ordinal, pair = cmd
                self.assertEqual(flag, "--indexed-pair")
            else:
                _, flag, snapshot, ranges, ordinal, pair = cmd
                self.assertEqual(flag, "--indexed-stream-pair")
                self.assertNotEqual(ranges, self.ranges)
                self.assertEqual(ranges.parent, cwd)
                self.assertEqual(ranges.stat().st_mode & 0o777, 0o400)
                self.assertEqual(ranges.read_bytes(), b"ranges\x00\xff")
                self.snapshots = {"frame": snapshot, "ranges": ranges}
            self.assertEqual(snapshot.parent, cwd)
            self.assertEqual(snapshot.stat().st_mode & 0o777, 0o400)
            self.assertNotEqual(snapshot, self.capture)
            self.assertEqual(snapshot.read_bytes(), b"generated capture")
            self.assertEqual(pair.name, "pair" + ordinal)
            self.calls.append(pair.name)
            pair.mkdir()
            for stage in ("vertex", "fragment"):
                data = (stage + ordinal).encode()
                (pair / (stage + ".spv")).write_bytes(data)
                meta = dict(stage=stage, capture_sha256=self.sha, spirv_sha256=hashlib.sha256(data).hexdigest(),
                            draw=dict(index_count=3, packet_word_offset=100 + int(ordinal)))
                if self.ranges is not None:
                    meta["draw"].update(segment_address=0x100000004, ordinal=int(ordinal))
                    meta["draw"].update(self.bad_draw)
                if self.fault == "capture":
                    meta["capture_sha256"] = "0" * 64
                if self.fault == "module":
                    meta["spirv_sha256"] = "0" * 64
                if self.fault == "draw" and stage == "fragment":
                    meta["draw"]["index_count"] = 4
                (pair / (stage + ".json")).write_text(json.dumps(meta))
        elif cmd[1] == "--target-env":
            _, _, target, spv = cmd
            self.assertEqual(target, "vulkan1.1")
            self.calls.append("validate " + spv.stem)
            if self.fault == "validate" and spv.parent.name == "pair1":
                raise subprocess.CalledProcessError(1, cmd)
        else:
            _, spv, stage, metal, abi, *flags = cmd
            self.calls.append("translate " + stage)
            self.assertEqual(flags, ["--inline-precise", "--scalar-regions"] +
                             (["--simd32-vertex"] if stage == "vertex" else []))
            self.assertEqual(spv.stem, stage)
            if self.fault == "translate" and spv.parent.name == "pair1":
                raise subprocess.CalledProcessError(2, cmd)
            if self.fault == "extra":
                (spv.parent / "extra").touch()
            if self.fault == "link":
                metal.symlink_to(self.capture)
            elif self.fault != "missing":
                metal.write_text(stage)
            abi.write_text(json.dumps(dict(entry_point=stage + "_main")))
            if self.fault in ("frame", "ranges") and spv.parent.name == "pair1" and stage == "fragment":
                path = self.snapshots[self.fault]
                path.chmod(0o600)
                path.write_bytes(bytes(path.stat().st_size))

    def test_stream_success(self):
        self.stream()
        self.check_success()
        self.assertTrue(all(not p.exists() for p in self.snapshots.values()))

    def test_stream_reject_before_tool(self):
        self.stream()
        self.ranges.write_bytes(b"changed")
        self.failed(self.argv)
        self.ranges.unlink()
        self.failed(self.argv)
        self.assertEqual(self.calls, [])

    def test_empty_stream_uses_frame_mode(self):
        self.stream()
        self.ranges.write_bytes(bytes(16))
        self.argv[3] = indexed_pack.capture_digest(self.capture, self.ranges)
        self.failed(self.argv)
        self.assertEqual(self.calls, [])

    def test_stream_metadata(self):
        self.stream()
        for key, bad in (("segment_address", [None, 0, -4, 5, 0x100000004 * 1.0]),
                         ("ordinal", [None, 1, False, 0.0])):
            for value in bad:
                with self.subTest(key=key, value=value):
                    self.bad_draw = {key: value}
                    self.failed(self.argv)

    def test_stream_recheck_after_tools(self):
        self.stream()
        for fault in ("frame", "ranges"):
            with self.subTest(fault=fault):
                self.fault = fault
                self.failed(self.argv)
                self.assertEqual(self.capture.read_bytes(), b"generated capture")
                self.assertEqual(self.ranges.read_bytes(), b"ranges\x00\xff")

    def test_success(self):
        self.check_success()

    def check_success(self):
        indexed_pack.main(self.argv)
        order = ["validate vertex", "translate vertex", "validate fragment", "translate fragment"]
        self.assertEqual(self.calls, ["pair0", *order, "pair1", *order])
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o700)
        self.assertEqual({p.name for p in self.output.iterdir()}, {"pair0", "pair1"})
        for pair in self.output.iterdir():
            manifest = json.loads((pair / "manifest.json").read_text())
            self.assertEqual(len(manifest), 8)
            self.assertEqual(manifest, {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                                        for p in pair.iterdir() if p.name != "manifest.json"})

    def failed(self, argv):
        before = set(self.root.iterdir())
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
            indexed_pack.main(argv)
        self.assertNotEqual(caught.exception.code, 0)
        self.assertEqual(set(self.root.iterdir()), before)

    def test_reject_before_tool(self):
        for key, value in (("--count", "0"), ("--sha256", "0" * 64), ("--first-draw", "first_draw")):
            argv = self.argv.copy()
            argv[argv.index(key) + 1] = value
            self.failed(argv)
        self.failed(self.argv[:4] + self.argv[6:])
        self.output.mkdir()
        self.failed(self.argv)
        self.assertEqual(self.calls, [])

    def test_no_partial_publication(self):
        for fault in ("capture", "module", "draw", "validate", "translate", "missing", "link", "extra"):
            with self.subTest(fault=fault):
                self.fault = fault
                self.failed(self.argv)
                self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main()
