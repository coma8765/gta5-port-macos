"""Terminal shader sidecars must match their source pack."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from frame_manifest import sha
from rt16_composition import checked, prepare
import rt16_specialize as stages


class CompositionTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.frame = Path(directory.name)
        self.pack = self.frame / "pack"
        self.pack.mkdir()
        (self.frame / "export").mkdir()
        module = sha(b"fragment")
        artifact = b"library"
        (self.pack / "pair").write_bytes(artifact)
        link = {"artifact_path": "pair", "artifact_sha256": sha(artifact),
                "fragment": {"module_sha256": module}}
        abi = {"resources": [{"type": "storage_buffer", "count": 1, "metal_index": 1}]}
        self.fragment = {"binding_remap": abi, "module_sha256": module}
        self.fragment.update(translation_key="original", request_sha256=sha(b"request"),
                             entry_point="fragment_main")
        link.update(pair_id="pair", fragment=self.fragment.copy())
        self.row = {"pair_id": "pair", "fragment": self.fragment, "metal_translation_manifest": "link",
                    "metal_translation_manifest_sha256": self.save(self.pack / "link", link)}
        for key, data in (("abi", json.dumps(abi)), ("msl", "device _12* x [[buffer(1)]]")):
            (self.pack / key).write_text(data)
            self.fragment[key + "_path"] = key
            self.fragment[key + "_sha256"] = sha(data.encode())
        self.reflection(self.fragment, "read", False)
        self.save(self.pack / "pack.json", {"draws": [self.row]})

    def save(self, path, obj):
        data = json.dumps(obj).encode()
        path.write_bytes(data)
        return sha(data)

    def reflection(self, stage, path, written):
        binding = {"kind": 1, "count": 1, "buffer_written": [written], "buffer_atomic": [False]}
        stage["reflection_path"] = path
        stage["reflection_sha256"] = self.save(self.frame / "export" / path, {"bindings": [binding]})

    def test_readonly(self):
        self.assertEqual(prepare(self.frame),
                         (sha(b"library"), sha(b"fragment"), "constant _12* x [[buffer(1)]]"))

    def test_nonterminal_only(self):
        self.assertEqual(stages.prepare(self.frame), {})
        self.save(self.pack / "pack.json", {"draws": [self.row, self.row, self.row]})
        self.assertEqual(stages.prepare(self.frame), {})
        with patch.object(stages, "inline_precise_arithmetic", return_value="inlined"):
            self.assertEqual(stages.prepare(self.frame), {(sha(b"library"), sha(b"fragment")): "inlined"})
        (self.pack / "msl").write_text("changed")
        with self.assertRaisesRegex(ValueError, "hash mismatch"):
            stages.prepare(self.frame)

    def test_writable_alias(self):
        other = self.fragment.copy()
        self.reflection(other, "write", True)
        self.save(self.pack / "pack.json", {"draws": [{"fragment": other}, self.row]})
        with self.assertRaisesRegex(ValueError, "read-only"):
            prepare(self.frame)

    def test_conflicting_translation(self):
        self.fragment["translation_key"] = "different"
        self.save(self.pack / "pack.json", {"draws": [self.row]})
        with self.assertRaisesRegex(ValueError, "fragment identity"):
            prepare(self.frame)

    def test_changed_library(self):
        (self.pack / "pair").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "hash mismatch"):
            prepare(self.frame)

    def test_escape(self):
        with self.assertRaisesRegex(ValueError, "outside pack"):
            checked(self.pack, "../export/read", self.fragment["reflection_sha256"])
