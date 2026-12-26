"""Terminal shader sidecars must match their source pack."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from frame_manifest import sha
from rt16_composition import checked, main, prepare
import rt16_specialize as stages
from test_metal_regions import fixture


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

    def guarded_input(self):
        text = ("template<typename T>\n"
                "[[clang::optnone]] T spvFMul(T l, T r)\n{\n    return l * r;\n}\n" + fixture(13))
        (self.pack / "msl").write_text(text)
        self.fragment["msl_sha256"] = sha(text.encode())
        self.save(self.pack / "pack.json", {"draws": [self.row]})

    def test_regions_keep_precision_and_sample_after_join(self):
        self.guarded_input()
        key, module, control = prepare(self.frame)
        candidate = prepare(self.frame, scalar_regions=True)
        self.assertEqual(candidate[:2], (key, module))
        self.assertNotIn("region_uv", control)
        source = candidate[2]
        self.assertIn("region_uv", source)
        for text in (source, control):
            self.assertIn("#pragma clang fp contract(off)", text)
            self.assertEqual(text.count(".sample("), 1)
            self.assertEqual(text.count("545259519u"), 2)
        self.assertLess(source.index("    else"), source.index(".sample("))

    def test_regions_require_a_transform_and_preserve_sample_count(self):
        with self.assertRaisesRegex(ValueError, "no new guarded"):
            prepare(self.frame, scalar_regions=True)
        self.guarded_input()
        with patch("rt16_composition.optimize_regions", return_value="no taps"):
            with self.assertRaisesRegex(ValueError, "sample count"):
                prepare(self.frame, scalar_regions=True)

    def test_isolated_libraries_preserve_runtime_format(self):
        self.guarded_input()
        args = [str(self.frame), "tools"]
        control, trial = self.frame / "control", self.frame / "trial"
        key, module, _ = prepare(self.frame)
        name = f"{key}-{module}.rt16"
        commands = []

        def compile_stub(command, *, check):
            self.assertTrue(check)
            if command[0].name == "metal":
                commands.append([str(c) for c in command[1:] if str(c).startswith("-")])
            command[-1].write_bytes(command[-3].read_bytes())

        with patch("rt16_composition.subprocess.run", side_effect=compile_stub):
            main(args + [str(control)])
            main(args + [str(trial), "--scalar-regions"])
            for root in (control, trial):
                header, data = (root / name).read_bytes().split(b"\n", 1)
                self.assertEqual(header.decode(), f"RT16v1 {key} {module} {sha(data)}")
                self.assertEqual(data.decode(), prepare(self.frame, scalar_regions=root == trial)[2])
            with self.assertRaisesRegex(ValueError, "separate empty"):
                main(args + [str(control), "--scalar-regions"])
            with self.assertRaisesRegex(ValueError, "reserved"):
                main(args + [str(trial)])
            self.assertEqual(len(commands), 2)
            for command in commands:
                self.assertEqual([s for s in command if not s.startswith("-fmodules-cache-path=")],
                                 ["-std=macos-metal2.3", "-c", "-o"])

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
        for regions in (False, True):
            with self.assertRaisesRegex(ValueError, "read-only"):
                prepare(self.frame, scalar_regions=regions)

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
