import contextlib
import io
import hmac
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import indexed_export_worker as worker
import indexed_pack


class IndexedExport(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.store = self.root / "private store"
        self.store.mkdir(mode=0o700)
        self.requests = self.root / "requests"
        tool = str(Path(sys.executable).absolute())
        self.argv = ["--requests", str(self.requests), "--store", str(self.store),
                     "--first-draw", tool, "--translate-stage", tool, "--spirv-val", tool,
                     "--idle-timeout", "1"]
        self.calls = []
        self.translations = []
        for name in ("build_pair", "build_grid"):
            mock = patch.object(indexed_pack, name, side_effect=self.build)
            mock.start()
            self.addCleanup(mock.stop)

    def build(self, run, args, snapshot, folder, ordinal, ranges):
        self.assertFalse(args.output.exists())
        self.assertFalse((args.capture.parent / "export.ready").exists())
        self.assertEqual(indexed_pack.capture_digest(snapshot, ranges), args.sha256)
        self.calls.append((args.sha256, folder.name, ordinal))
        self.translations.append(args.translations)
        if args.batch_stream and ranges is not None:
            self.assertTrue(folder.is_dir())
        else:
            folder.mkdir()

    def request(self, counts=b"1 0\n", extended=False):
        self.requests.mkdir(mode=0o700, exist_ok=True)
        draft = self.requests / "draft"
        draft.mkdir(mode=0o700)
        frame = draft / "frame.ps5s"
        frame.write_bytes(b"synthetic frame")
        ranges = draft / "ranges.bin" if extended else None
        if ranges:
            ranges.write_bytes(b"synthetic ranges")
        (draft / "request.ready").write_bytes(counts)
        for path in draft.iterdir():
            path.chmod(0o600)
        return draft.rename(self.requests / indexed_pack.capture_digest(frame, ranges))

    def reject(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as exc:
            worker.main(self.argv)
        self.assertEqual(exc.exception.code, 1)
        self.assertFalse(self.calls)

    def test_private_translation_inputs(self):
        self.request()
        root = self.root / "cache"
        root.mkdir(mode=0o700)
        self.argv += ["--translation-cache", str(root)]
        with patch.dict(os.environ, PS5_INDEXED_TRANSLATION_KEY="bad"):
            self.reject()
        archive = root / "translations.v1"
        archive.write_bytes(bytes(128))
        archive.chmod(0o600)
        with patch.dict(os.environ, PS5_INDEXED_TRANSLATION_KEY="11"*32):
            self.reject()
        # Even authenticated older or malformed entries must obey bounds.
        body = worker.PrivateTranslations._entry.pack(bytes(32), 1, 0xffffffff)
        signature = hmac.digest(bytes.fromhex("11"*32), b"indexed-translations-v1" + body, "sha256")
        archive.write_bytes(signature + body)
        with patch.dict(os.environ, PS5_INDEXED_TRANSLATION_KEY="11"*32):
            self.reject()
        archive.rename(root / "target")
        archive.symlink_to(root / "target")
        with patch.dict(os.environ, PS5_INDEXED_TRANSLATION_KEY="11"*32):
            self.reject()

    def test_serial_export(self):
        a = self.request()
        b = self.request(b"2 1\n", True)
        worker.main(self.argv + ["--limit", "2"])
        self.assertCountEqual(self.calls, [(a.name, "pair0", 0), (b.name, "pair0", 0),
                                           (b.name, "pair1", 1), (b.name, "grid0", 0)])
        for item in (a, b):
            self.assertTrue((item / "export.ready").is_file())
            self.assertFalse((item / "export.failed").exists())
            self.assertTrue((self.store / item.name / "pair0").is_dir())
        self.assertTrue((self.store / b.name / "grid0").is_dir())
        self.assertEqual(len(set(self.translations)), 1)
        self.requests = self.root / "next-requests"
        self.store = self.root / "next-store"
        self.store.mkdir(mode=0o700)
        self.argv[1], self.argv[3] = str(self.requests), str(self.store)
        self.request()
        worker.main(self.argv)
        self.assertIsNot(self.translations[0], self.translations[-1])

    def batch(self, counts, expected):
        plain = self.request()
        item = self.request(counts, True)

        def emit(cmd, *, cwd, **kwargs):
            tool, flag, frame, ranges, draws, grids, target = cmd
            self.assertEqual(tool, Path(self.argv[self.argv.index("--first-draw") + 1]))
            self.assertEqual(flag, "--indexed-stream-batch")
            self.assertEqual(f"{draws} {grids}\n".encode(), counts)
            self.assertEqual(indexed_pack.capture_digest(frame, ranges), item.name)
            self.assertEqual((frame.parent, ranges.parent, target.parent), (cwd, cwd, cwd))
            self.assertFalse((item / "export.ready").exists())
            self.assertFalse((self.store / item.name).exists())
            target.mkdir()
            for name in expected:
                (target / name).mkdir()

        with patch.object(indexed_pack.subprocess, "run", side_effect=emit) as action:
            worker.main(self.argv + ["--batch-stream", "--limit", "2"])
        action.assert_called_once()
        self.assertCountEqual(self.calls, [(plain.name, "pair0", 0)] +
                              [(item.name, name, int(name[4:])) for name in expected])
        self.assertEqual({p.name for p in (self.store / item.name).iterdir()}, set(expected))
        for request in (plain, item):
            self.assertTrue((request / "export.ready").is_file())
            self.assertFalse((request / "export.failed").exists())

    def test_batch_draws(self):
        self.batch(b"1 0\n", ["pair0"])

    def test_batch_grids(self):
        self.batch(b"0 1\n", ["grid0"])

    def test_batch_mixed(self):
        self.batch(b"2 1\n", ["pair0", "pair1", "grid0"])

    def test_batch_failure(self):
        item = self.request(b"2 1\n", True)
        self.argv.append("--batch-stream")
        with patch.object(indexed_pack.subprocess, "run",
                          side_effect=subprocess.CalledProcessError(1, "first_draw")) as action:
            self.reject()
        action.assert_called_once()
        self.assertEqual(action.call_args.args[0][1], "--indexed-stream-batch")
        self.assertEqual((item / "export.failed").stat().st_mode & 0o777, 0o600)
        self.assertFalse((item / "export.ready").exists())
        self.assertFalse((self.store / item.name).exists())

    def test_wait_for_publication(self):
        def publish(_):
            if not self.requests.exists():
                self.item = self.request()
                (self.item / "request.ready").rename(self.item / "request.tmp")
            else:
                self.assertFalse(self.calls)
                (self.item / "request.tmp").rename(self.item / "request.ready")
        with patch.object(worker.time, "sleep", side_effect=publish):
            worker.main(self.argv)
        self.assertEqual(len(self.calls), 1)

    def test_idle_timeout(self):
        with patch.object(worker.time, "monotonic", side_effect=[0, 2]):
            worker.main(self.argv)
        self.assertFalse(self.requests.exists())

    def test_reject_before_compile(self):
        for counts in (b"0 0\n", b"1 1\n", b"4097 0\n", b"1 0", b"1 0\n2 3\n"):
            with self.subTest(counts=counts):
                item = self.request(counts)
                self.reject()
                self.assertTrue((item / "export.failed").is_file())
                item.rename(self.root / ("rejected-" + counts.hex()))

    def test_wrong_digest(self):
        item = self.request(extended=True)
        (item / "ranges.bin").write_bytes(b"changed after publication")
        self.reject()
        self.assertTrue((item / "export.failed").is_file())
        self.assertFalse((self.store / item.name).exists())

    def test_invalid_name(self):
        item = self.request()
        item.rename(self.requests / item.name.upper())
        self.reject()

    def test_symlink(self):
        item = self.request()
        frame = item / "frame.ps5s"
        frame.symlink_to(frame.rename(self.root / "other"))
        self.reject()
        self.assertTrue((item / "export.failed").is_file())

    def test_request_symlink(self):
        item = self.request()
        other = item.rename(self.root / "other")
        item.symlink_to(other, target_is_directory=True)
        self.reject()
        self.assertFalse((other / "export.failed").exists())

    def test_private_inputs(self):
        item = self.request()
        (item / "frame.ps5s").chmod(0o644)
        self.reject()
        self.assertTrue((item / "export.failed").is_file())

    def test_existing_response(self):
        item = self.request()
        marker = item / "export.ready"
        marker.write_bytes(b"prior response")
        self.reject()
        self.assertEqual(marker.read_bytes(), b"prior response")
        self.assertFalse((item / "export.failed").exists())

    def test_existing_output(self):
        item = self.request()
        existing = self.store / item.name
        existing.mkdir()
        self.reject()
        self.assertTrue(existing.is_dir())
        self.assertTrue((item / "export.failed").is_file())

    def test_compile_failure(self):
        item = self.request()
        with patch.object(indexed_pack, "build_pair", side_effect=ValueError("bad program")):
            self.reject()
        self.assertFalse((self.store / item.name).exists())
        self.assertFalse((item / "export.ready").exists())
        self.assertEqual((item / "export.failed").stat().st_mode & 0o777, 0o600)


if __name__ == "__main__":
    unittest.main()
