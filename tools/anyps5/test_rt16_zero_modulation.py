"""Synthetic pack checks. No guest, private shader, or Metal toolchain required."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import rt16_zero_modulation as zero
from frame_manifest import sha


class ZeroModulationTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.frame = Path(tmp.name)
        self.pack = self.frame / "pack"
        self.pack.mkdir()
        export = self.frame / "export"
        export.mkdir()
        self.row = {"pair_id": "synthetic", "metal_translation_manifest": "link.json"}
        library = b"MTLBoriginal"
        (self.pack / "original").write_bytes(library)
        self.link = dict(self.row, artifact_path="original", artifact_sha256=sha(library),
                         status="translated")
        stages = {}
        fragment = b"{\n    uint4 lanes = spvSubgroupBallot(live);\n    unused();\n}\n"
        self.expected = (b"{\n    if (!live && !gl_HelperInvocation) discard_fragment();\n"
                         b"    out_mrt_0=float4(0.0f);\n}\n")
        for name, source in (("vertex", b"vertex"), ("fragment", fragment)):
            module = sha(name.encode())
            (export / (module + ".spv")).write_bytes(name.encode())
            abi = json.dumps([name]).encode()
            stages[name] = sha(source), sha(abi)
            (self.pack / name).write_bytes(source)
            (self.pack / (name + ".json")).write_bytes(abi)
            common = dict(module_sha256=module, entry_point=name + "_main",
                          binding_remap=[name], request_sha256=sha(abi), translation_key=sha(source))
            self.link[name] = dict(common, artifact_sha256=sha(library), artifact_path="original")
            self.row[name] = dict(common, msl_path=name, msl_sha256=sha(source),
                                  abi_path=name + ".json", abi_sha256=sha(abi))
        keys = patch.multiple(zero, LIBRARY=sha(library), VERTEX=sha(b"vertex"),
                              FRAGMENT=sha(b"fragment"), STAGES=stages, OUTPUT_MSL=sha(self.expected))
        keys.start()
        self.addCleanup(keys.stop)
        self.save()

    def save(self):
        link = json.dumps(self.link).encode()
        (self.pack / "link.json").write_bytes(link)
        self.row["metal_translation_manifest_sha256"] = sha(link)
        (self.pack / "pack.json").write_text(json.dumps({"draws": [self.row]}))

    def test_build(self):
        data = b"MTLBsynthetic"
        def compile_tool(args, check):
            self.assertTrue(check)
            if args[0].name == "metal":
                self.assertEqual(args[-3].read_bytes(), self.expected)
            args[-1].write_bytes(data)
        with patch.object(zero.subprocess, "run", side_effect=compile_tool):
            path = zero.build(self.frame, Path("tools"), self.frame / "output")
        keys = zero.LIBRARY, zero.VERTEX, zero.FRAGMENT
        self.assertEqual(path.name, "-".join(keys) + ".rt16-zero")
        header = " ".join(("RT16zero1", *keys, sha(data))) + "\n"
        self.assertEqual(path.read_bytes(), header.encode() + data)

    def test_artifacts(self):
        for file in [self.pack / name for name in ("original", "vertex", "fragment",
                                                  "vertex.json", "fragment.json", "link.json")] + list(
                                                      (self.frame / "export").glob("*.spv")):
            with self.subTest(file=file):
                data = file.read_bytes()
                file.write_bytes(data + b"!")
                with self.assertRaisesRegex(ValueError, "hash mismatch"):
                    zero.prepare(self.frame)
                file.write_bytes(data)

    def test_identity(self):
        for name in ("vertex", "fragment"):
            for field in ("entry_point", "module_sha256", "translation_key", "binding_remap",
                          "artifact_sha256", "request_sha256"):
                with self.subTest(stage=name, field=field), patch.dict(self.link[name], {field: "other"}):
                    self.save()
                    with self.assertRaises(ValueError):
                        zero.prepare(self.frame)
            with patch.dict(self.row[name], module_sha256=sha(b"unknown")):
                self.save()
                with self.assertRaisesRegex(ValueError, "pair missing"):
                    zero.prepare(self.frame)

    def test_changed_binding(self):
        self.row["vertex"]["binding_remap"] = self.link["vertex"]["binding_remap"] = []
        self.save()
        with self.assertRaisesRegex(ValueError, "binding mismatch"):
            zero.prepare(self.frame)

    def test_rehashed_source(self):
        self.row["fragment"]["msl_sha256"] = sha(b"altered")
        (self.pack / "fragment").write_bytes(b"altered")
        self.save()
        with self.assertRaisesRegex(ValueError, "unexpected source"):
            zero.prepare(self.frame)

    def test_rewrite_guards(self):
        original = (self.pack / "fragment").read_text()
        for source in ("", original * 2, "// changed\n" + original):
            with self.assertRaises(ValueError):
                zero.specialize(source)


if __name__ == "__main__":
    unittest.main()
