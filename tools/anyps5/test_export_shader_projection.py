"""No private captures, shader tools or guest required."""
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import export_shader_projection as projection


class ProjectionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.frame = self.root / "projected/12"
        self.work = self.root / "exporter"
        self.bundle = self.work / "runs/projection-abc"
        self.frame.mkdir(parents=True)
        (self.frame / "frame.ps5s").write_bytes(b"input")
        self.bundle.parent.mkdir(parents=True)
        (self.work / "inspect_continuation_export.py").write_text(
            "def inspect_capture(path):\n"
            "    return dict(origin=2, sequence=12, capture_sha256='abc'), {}\n"
            "def inspect_export(bundle, previous):\n"
            "    return dict(capture_sha256='abc', draw_count=2, translated_pairs=2)\n")
        self.report = dict(capture_sha256="abc", draw_count=2, translated_pairs=2)

    def prepare(self):
        self.bundle.mkdir()
        for folder in ("export", "pack", "storage-proofs"):
            (self.bundle / folder).mkdir()
        (self.bundle / "storage-proof-candidates.txt").write_bytes(b"")

    def test_handoff(self):
        def regenerate(args, check):
            self.assertTrue(check)
            capture = Path(args[2])
            self.assertEqual(capture.parent.parent, self.root)
            self.assertTrue(capture.samefile(self.frame / "frame.ps5s"))
            self.assertEqual(args[3], self.bundle.name)
            self.prepare()

        with patch.object(projection.subprocess, "run", regenerate):
            projection.run(self.work, self.frame)
        self.assertFalse(list(self.root.glob(".projection-*")))
        for name in ("export", "pack"):
            self.assertTrue((self.frame / name).samefile(self.bundle / name))
        self.assertFalse((self.frame / "registration.json").exists())

    def test_rejects_live_directory_or_wrong_sequence(self):
        with patch.object(projection.subprocess, "run") as call:
            for other in (self.root / "12", self.root / "projected/13"):
                other.mkdir()
                (other / "frame.ps5s").write_bytes(b"input")
                with self.assertRaises(ValueError):
                    projection.run(self.work, other)
            call.assert_not_called()

    def test_rejects_incomplete_foreign_and_storage_proof(self):
        self.prepare()
        for change in (dict(draw_count=0), dict(translated_pairs=1), dict(capture_sha256="xyz")):
            with self.assertRaises(ValueError):
                projection.publish(self.frame, self.bundle, self.report | change, "abc")
        for path in ("storage-proofs/12.json", "storage-proof-candidates.txt"):
            (self.bundle / path).write_bytes(b"12")
            with self.assertRaises(ValueError):
                projection.publish(self.frame, self.bundle, self.report, "abc")
            (self.bundle / path).unlink()
        for name in ("export", "pack"):
            self.assertFalse((self.frame / name).is_symlink())
