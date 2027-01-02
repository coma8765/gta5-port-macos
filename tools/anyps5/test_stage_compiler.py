"""Generated stage contract checks. No capture or Metal device required."""

import base64
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from frame_manifest import sha, validate_module
from stage_compiler import check_reflection, lower_indexed_vertex, translate_stage, verify_stage

sys.path.insert(0, str(Path(__file__).parent / "metal"))
from test_vertex_ballot import GATE, assemble, module


class StageContract(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.original, self.lowered, self.metal, self.abi = [
            root / name for name in ("input.spv", "lower.spv", "stage.metal", "abi.json")]
        assemble(assembler, module(GATE), self.original)
        self.vertex = validate_module(self.original, "vertex", validator, 35)

    def test_consumed_module(self):
        effective = lower_indexed_vertex(self.vertex, helper, validator, self.lowered, 35)
        self.assertNotEqual(self.vertex.digest, effective.digest)
        abi = translate_stage(effective, helper, self.metal, self.abi, [], indexed=True,
                              original_digest=self.vertex.digest)
        self.assertEqual(base64.b64decode(abi["translated_spirv_base64"]), self.lowered.read_bytes())
        self.assertEqual(abi["translated_spirv_sha256"], sha(self.lowered.read_bytes()))
        self.assertEqual(abi["msl_sha256"], sha(self.metal.read_bytes()))
        self.assertEqual(json.loads(self.abi.read_bytes())["entry_point"], "vertex_main")
        with self.assertRaisesRegex(ValueError, "wrong_metal_entry_point"):
            verify_stage("vertex", abi, self.metal.read_text().replace("vertex_main", "wrong"), effective.digest)
        with self.assertRaisesRegex(ValueError, "cached_stage_identity_mismatch"):
            verify_stage("vertex", abi, self.metal.read_text(), self.vertex.digest)
        with self.assertRaisesRegex(ValueError, "producer_descriptor_is_not_in_metal_abi"):
            check_reflection("vertex", abi, dict(bindings=[dict(set=0, binding=1, kind=1, count=1)]))

    def test_validation_stops_before_cross(self):
        with self.assertRaisesRegex(ValueError, "fragment packet_word_offset=35 wrong_spirv_entry"):
            validate_module(self.original, "fragment", validator, 35)
        with self.assertRaisesRegex(FileNotFoundError, "vertex packet_word_offset=35"):
            validate_module(self.original, "vertex", self.original.parent / "missing", 35)
        with self.assertRaises(FileNotFoundError):
            translate_stage(self.vertex, self.original.parent / "missing", self.metal, self.abi, [])
        # Remove OpFunctionEnd. Entry and instruction framing still parse.
        self.lowered.write_bytes(self.original.read_bytes()[:-4])
        with patch("stage_compiler.run") as lower:
            with self.assertRaisesRegex(ValueError, "vertex packet_word_offset=35") as failure:
                lower_indexed_vertex(self.vertex, helper, validator, self.lowered, 35)
            self.assertIsInstance(failure.exception.__cause__, subprocess.CalledProcessError)
            lower.assert_called_once_with(helper, "--lower-indexed", self.original, self.lowered)
        self.assertFalse(self.metal.exists())
        self.assertFalse(self.abi.exists())


if __name__ == "__main__":
    helper, assembler, validator = map(Path, sys.argv[1:])
    unittest.main(argv=sys.argv[:1])
