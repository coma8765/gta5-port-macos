"""Terminal shader sidecars must match their source pack."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from frame_manifest import sha
from metal_pack import optimize_fragment
from rt16_composition import checked, prepare
import rt16_finite_domain as finite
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

    def test_opt_in_only_after_normal_transforms(self):
        expected = prepare(self.frame)
        with patch.object(finite, "specialize", return_value="optimized") as rewrite:
            self.assertEqual(prepare(self.frame), expected)
            rewrite.assert_not_called()
            self.assertEqual(prepare(self.frame, finite_domain=True), (*expected[:2], "optimized"))
            rewrite.assert_called_once_with(expected[2])

    def test_source_gate(self):
        with self.assertRaisesRegex(ValueError, "unsupported finite-domain source"):
            prepare(self.frame, finite_domain=True)
        (self.pack / "msl").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "hash mismatch"):
            prepare(self.frame, finite_domain=True)

    def test_preserve_literal_spelling(self):
        self.assertEqual(finite.literals("fn(0.031250000, 0.06250)", 2), ["0.031250000", "0.06250"])
        with self.assertRaisesRegex(ValueError, "arithmetic literals"):
            finite.literals("fn(0.125)", 2)

    def test_pack_keeps_unreviewed_source_and_checks_normalized_input(self):
        abi = self.fragment["binding_remap"]
        original = "device _12* x [[buffer(1)]]"
        normalized = "constant _12* x [[buffer(1)]]"
        with patch.object(finite, "specialize", return_value="optimized") as rewrite:
            self.assertEqual(optimize_fragment(original, abi), original)
            rewrite.assert_not_called()
            with patch.object(finite, "INPUT_SHA", sha(normalized.encode())):
                self.assertEqual(optimize_fragment(original, abi), "optimized")
                self.assertEqual(optimize_fragment(original + " ", abi), original + " ")
            rewrite.assert_called_once_with(normalized)

    def test_already_optimized_pack(self):
        with patch.object(finite, "OUTPUT_SHA", sha(b"optimized")):
            self.assertEqual(finite.specialize("optimized"), "optimized")

    def test_output_gate(self):
        # Exercise the independent output pin with a synthetic layout.
        lines = ["\n"] * 700
        for i in (159, 166, 171, 588, 589, 590):
            lines[i - 1] = "0.625\n"
        for i in (294, 450):
            lines[i - 1] = "0.25 0.125\n"
        for i in (509, 513, 516):
            lines[i - 1] = "    float4 x = tex.sample(s, float2(u, as_type<float>(_1641)));\n"
        for index in (11745, 11791, 11828):
            lines[550] = lines[550].rstrip() + f"    uint _{index} = 0u;\n"
        source = "".join(lines)
        with patch.object(finite, "INPUT_SHA", sha(source.encode())):
            with self.assertRaisesRegex(ValueError, "unexpected finite-domain output"):
                finite.specialize(source)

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
