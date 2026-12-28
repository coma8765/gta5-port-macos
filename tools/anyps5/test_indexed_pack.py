"""Exercise the pinned compiler with a generated two-draw capture only."""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

import indexed_pack as exporter


fixture = compiler = translator = validator = None


class IndexedPack(unittest.TestCase):
    def setUp(self):
        if not fixture:
            self.skipTest("run with the pinned fixture and compiler binaries through CTest")
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.frame = self.root / "frame.ps5s"
        subprocess.run([fixture, "--write-synthetic", self.frame], check=True)
        self.data = self.frame.read_bytes()
        self.digest = exporter.sha(self.data)
        self.draws = exporter.identities(self.data)
        self.env = dict(os.environ, ANYPS5_SHADER_CACHE_DIR=str(self.root / "cache"))
        self.env.pop("ANYPS5_NO_SHADER_CACHE", None)

    def compile_pair(self, ordinal, name, error=None):
        pair = self.root / name
        result = subprocess.run([compiler, "--indexed-pair", self.frame, str(ordinal), pair],
                                env=self.env, capture_output=True, text=True)
        if error:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
            self.assertFalse(pair.exists())
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        return pair

    def test_identity(self):
        self.assertEqual([d["packet_word_offset"] for d in self.draws], [35, 95])
        cold = self.compile_pair(0, "cold")
        self.assertTrue(list((self.root / "cache").rglob("*.bin")))
        warm = self.compile_pair(0, "warm")
        second = self.compile_pair(1, "second")
        for stage in exporter.STAGES:
            spv = (cold / (stage + ".spv")).read_bytes()
            for pair in (warm, second):
                self.assertEqual(spv, (pair / (stage + ".spv")).read_bytes())
            module = json.loads((warm / (stage + ".json")).read_bytes())
            exporter.check_module(module, stage, self.draws[0], self.digest, spv)
            self.assertEqual(module["draw"], dict(self.draws[0], index_width=2, instance_count=2,
                             index_address=0x9002, base_vertex=1, minimum_vertex=1, maximum_vertex=3))
            for key in ("ordinal", "segment_address", "packet_word_offset"):
                with self.subTest(key=key), self.assertRaisesRegex(ValueError, "indexed_draw_mismatch"):
                    forged = dict(module, draw=dict(module["draw"], **{key: module["draw"][key]+1}))
                    exporter.check_module(forged, stage, self.draws[0], self.digest, spv)
        self.compile_pair(2, "missing", "unsupported_indexed_selection")
        self.compile_pair("1x", "bad", "invalid_indexed_ordinal")

        # Keep code identical while changing the current user bank and stage header.
        for offset, reason in ((44 + 4*17, "missing_range"),
                               (self.data.index(struct.pack("<II", 0x8a, 0x80012000))+4,
                                "mismatched_indexed_stage_resources")):
            changed = bytearray(self.data)
            changed[offset+1] ^= 1
            struct.pack_into("<I", changed, len(changed)-4, zlib.crc32(changed[:-4]))
            self.frame.write_bytes(changed)
            self.compile_pair(0, "invalid", reason)

    def test_receipt_pipe(self):
        if not translator:
            self.skipTest("set INDEXED_TRANSLATE_STAGE and INDEXED_SPIRV_VAL to test Metal export")
        output = self.root / "pack"
        command = [sys.executable, "-B", exporter.__file__, self.frame, output, "--sha256", self.digest,
                   "--first-draw", compiler, "--translate-stage", translator, "--receipt-fd"]

        def export(writer, spirv_val):
            return subprocess.run([*command, str(writer), "--spirv-val", spirv_val],
                                  pass_fds=(writer,), capture_output=True)

        def through_pipe(spirv_val):
            reader, writer = os.pipe()
            with os.fdopen(reader, "rb") as pipe:
                with os.fdopen(writer, "wb"):
                    status = export(writer, spirv_val)
                return status, pipe.read()

        with tempfile.TemporaryFile() as file:
            rejected = export(file.fileno(), validator)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn(b"invalid_indexed_receipt_pipe", rejected.stderr)
            self.assertEqual(file.tell(), 0)
        failed, receipt = through_pipe(self.root / "missing-validator")
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual(receipt, b"")
        self.assertFalse(output.exists())
        result, receipt = through_pipe(validator)
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = struct.pack("<4s32sI", b"IPN1", bytes.fromhex(self.digest), 2)
        self.assertEqual({p.name for p in output.iterdir()}, {"pair0", "pair1"})
        for i, offset in enumerate((35, 95)):
            pair = output / f"pair{i}"
            self.assertEqual({p.name for p in pair.iterdir()}, exporter.ARTIFACTS | {"manifest.json"})
            pin = bytes.fromhex(exporter.sha((pair / "manifest.json").read_bytes()))
            expected += struct.pack("<II32s", i, offset, pin)
        self.assertEqual(receipt, expected)
        self.assertNotIn(receipt, result.stdout + result.stderr)

    def test_pack(self):
        if not translator:
            self.skipTest("set INDEXED_TRANSLATE_STAGE and INDEXED_SPIRV_VAL to test Metal export")
        args = SimpleNamespace(first_draw=compiler, translate_stage=translator, spirv_val=validator,
                               sha256=self.digest, capture=self.frame, output=self.root / "pack")
        # A manifest swapped as soon as the pack is published cannot supply its own pin.
        rename = Path.rename
        original = None

        def replace_manifest(source, target):
            nonlocal original
            rename(source, target)
            manifest = target / "pair0/manifest.json"
            original = manifest.read_bytes()
            manifest.write_bytes(original + b" ")

        with patch.object(Path, "rename", replace_manifest):
            receipt = exporter.pack(args)
        ordinal, offset, pin = struct.unpack_from("<II32s", receipt, 40)
        self.assertEqual((ordinal, offset, pin.hex()), (0, 35, exporter.sha(original)))
        self.assertNotEqual(pin.hex(), exporter.sha((args.output / "pair0/manifest.json").read_bytes()))
        for i, draw in enumerate(self.draws):
            pair = args.output / f"pair{i}"
            manifest = json.loads((pair / "manifest.json").read_bytes())
            self.assertEqual(manifest, {n: exporter.sha((pair / n).read_bytes()) for n in exporter.ARTIFACTS})
            module = json.loads((pair / "fragment.json").read_bytes())
            self.assertEqual(module["draw"]["ordinal"], i)
            self.assertEqual(module["draw"]["packet_word_offset"], draw["packet_word_offset"])
            state = module["color_exports"]
            self.assertEqual(state, dict(shader_mask=0xffffff, target_mask=15, export_formats=0x454444))
            abi = json.loads((pair / "fragment.abi.json").read_bytes())
            msl = (pair / "fragment.metal").read_text()
            self.assertEqual(len(abi["outputs"]), 6)
            self.assertEqual(exporter.check_exports(state, abi, msl), [0])
            abi["outputs"].pop()
            with self.assertRaisesRegex(ValueError, "indexed_export_mismatch"):
                exporter.check_exports(state, abi, msl)
        with self.assertRaisesRegex(ValueError, "output_exists"):
            exporter.pack(args)
        args.output = self.root / "failed"
        args.sha256 = "0"*64
        with self.assertRaisesRegex(ValueError, "capture_digest_mismatch"):
            exporter.pack(args)
        self.assertFalse(args.output.exists())
        args.sha256 = self.digest
        args.spirv_val = self.root / "missing-validator"
        with self.assertRaises(FileNotFoundError):
            exporter.pack(args)
        self.assertFalse(args.output.exists())


if __name__ == "__main__":
    fixture, compiler = sys.argv[1:3]
    translator, validator = sys.argv[3:5] or (None, None)
    unittest.main(argv=sys.argv[:1])
