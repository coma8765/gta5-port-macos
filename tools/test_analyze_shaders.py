"""Small generated fixtures only. No game, GPU or network is needed."""
import contextlib
import csv
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest import mock

import analyze_shaders as audit

PROBE = Path(os.environ.get("PS5_TEST_SHADER_PROBE", audit.DEFAULT_PROBE))
END = 0xBF810000
# Synthetic pixel export sequence from tools/anyps5/test_archive_replay.py.
PIXEL = (0xF4280100, 0xFA000020, 0xBF8CC07F, 0xD52F0002, 0xA04,
         0xD52F0003, 0xE06, 0xF8001C0F, 0x302, END)


def raw(*words):
    return struct.pack(f"<{len(words)}I", *words)


def synthetic_pak():
    # Minimal literal-only LZ4 records following tools/test_extract_graphics.py.
    def record(stage):
        header = bytearray(112 if stage == 0 else 96)
        if stage == 0:
            header[92] = 2
            struct.pack_into("<Q", header, 32, 64)
            struct.pack_into("<4I", header, 96, 0x20c, 0, 0x20d, 0)
        struct.pack_into("<II", header, 0, 0x34333231, 24)
        struct.pack_into("<II", header, 64, len(header), 16)
        header[90] = stage
        allocation = struct.pack("<QQ", len(header), 16) + header + raw(END, 0, 0, 0)
        block = bytes((240, len(allocation)-15)) + allocation
        return raw(len(block)) + block

    data = record(1)*2 + record(2) + record(0)*2
    digest = hashlib.sha1(data).digest()
    entry = bytearray(53)
    struct.pack_into("<QQI20s", entry, 8, len(data), len(data), 0, digest)
    index = bytearray(208)
    struct.pack_into("<QQQ20s", index, 112, 0, len(data), len(data), digest)
    index.extend("GlobalShaderCache-SF_PS5.bin".encode("utf-16le"))
    end = bytearray(230)
    struct.pack_into("<IIQQ", end, 25, 0x5A6F12E1, 9, len(entry)+len(data), len(index))
    return entry + data + index + end


class Audit(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.out = self.root / "report"

    def source(self, name, contents):
        file = self.root / name
        file.write_bytes(contents)
        return file

    def invoke(self, *args):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return audit.main(["--probe", str(PROBE), *map(str, args), "--quiet", "--out", str(self.out)])

    def rows(self, name):
        with (self.out / (name + ".csv")).open(newline="") as stream:
            return list(csv.DictReader(stream))

    def summary(self):
        return json.loads((self.out / "summary.json").read_text())

    @unittest.skipUnless(os.access(PROBE, os.X_OK), "build shader_probe to run native tests")
    def test_embedded_sections_and_invalid_register(self):
        # A minimal CPU ELF contains a separate AMDGPU ELF. No code is run.
        blob = bytearray(1024)
        ident = b"\x7fELF\2\1\1"
        struct.pack_into("<16sHHIQQQI6H", blob, 0, ident, 2, 62, 1, 128, 64, 0, 0, 64, 56, 1, 0, 0, 0)
        struct.pack_into("<II6Q", blob, 64, 1, 5, 0, 0, 0, len(blob), len(blob), 1)
        base = 128
        names = b"\0.shader_text\0.shader_header\0"
        struct.pack_into("<16sHHIQQQI6H", blob, base, ident, 2, 224, 1, 0, 0, 512, 0, 64, 0, 0, 64, 4, 3)
        for i, (name, offset, size) in enumerate(((1, 256, 16), (14, 272, 112), (0, 384, len(names))), 1):
            struct.pack_into("<I20xQQ", blob, base+512+i*64, name, offset, size)
        blob[base+384:base+384+len(names)] = names
        struct.pack_into("<I", blob, base+256, END)
        header = base+272
        struct.pack_into("<II", blob, header, 0x34333231, 24)
        struct.pack_into("<Q", blob, header+32, 64)
        struct.pack_into("<II", blob, header+64, 112, 16)
        blob[header+90] = 1
        blob[header+92] = 2
        struct.pack_into("<4I", blob, header+96, 8, 0, 9, 0)
        src = self.source("eboot.bin", blob)
        self.assertEqual(self.invoke(src, "--inventory-only"), 0)
        record, = self.rows("records")
        self.assertEqual((record["layout"], record["stage"]), ("embedded_elf", "pixel"))
        self.assertEqual(int(record["eboot_code_offset"]), base+256)
        self.out = self.root / "second"
        blob[header+96] ^= 1
        src.write_bytes(blob)
        self.assertEqual(self.invoke(src, "--inventory-only"), 1)
        self.assertIn("register pair", self.rows("sources")[0]["detail"])

    def test_live_evidence_is_stage_specific_and_bound_to_capture(self):
        import zlib
        def sha(blob):
            return hashlib.sha256(blob).hexdigest()

        def save(name, obj):
            path = self.root / name
            path.parent.mkdir(exist_ok=True, parents=True)
            data = json.dumps(obj).encode()
            path.write_bytes(data)
            return sha(data)

        self.source("pixel-found.bin", raw(END))
        self.source("primitive-unseen.bin", raw(END))
        self.source("compute-skipped.bin", raw(END))
        capture = struct.pack("<4sIIIIQI", b"PS5S", 1, 2, 1, 7, 0, 2) + bytes(36)
        for addr, code in ((256, raw(1, END)), (512, raw(END))):
            capture += struct.pack("<QI", addr, len(code)) + code
        capture += raw(zlib.crc32(capture))
        self.source("frame.ps5s", capture)
        draw = dict(status="translated", pair_id="pair", packet_word_offset=10,
                    vertex=dict(guest_entry=256, status="translated"),
                    fragment=dict(guest_entry=512, status="translated"))
        packet = dict(sequence=7, capture_sha256=sha(capture), draws=[draw], draw_count=1)
        manifest = save("export/frame.json", packet)
        library = b"MTLBfixture"
        (self.root/"pack/artifacts").mkdir(parents=True)
        path = self.source("pack/artifacts/sample.metallib", library)
        meta = dict(status="translated", pair_id="pair", artifact_path="artifacts/sample.metallib",
                    capture_sha256=sha(capture), source_frame_sha256=manifest,
                    artifact_sha256=sha(library), toolchain_sha256="t")
        draw["metal_translation_manifest"] = "metal/draw.json"
        draw["metal_translation_manifest_sha256"] = save("pack/metal/draw.json", meta)
        pack = save("pack/pack.json", dict(packet, toolchain_sha256="t", source_frame_sha256=manifest))
        save("index.json", dict(version=2, sources=[
            dict(frame_directory=str(self.root), keys=["a"*64], pack_sha256=pack)]))
        args = self.root, "--inventory-only", "--live-index", self.root/"index.json"
        self.assertEqual(self.invoke(*args), 0)
        self.assertEqual(self.summary()["live_index"]["matched_shaders"], 1)
        self.assertEqual(self.summary()["live_index"]["matched_draws"], 0)
        self.assertEqual({r["stage"]: r["status"] for r in self.rows("live_coverage")},
                         {"pixel": "observed", "primitive": "unobserved"})
        self.out = self.root / "tampered"
        path.write_bytes(library + b"x")
        with self.assertRaises(SystemExit):
            self.invoke(*args)
        self.assertFalse(self.out.exists())

    def test_same_stage_duplicates_only(self):
        f = self.source("pixel-a.bin", raw(END))
        self.source("pixel-b.bin", raw(END))
        self.source("primitive-a.bin", raw(END))
        self.source("eboot.bin", raw(END))
        self.assertEqual(self.invoke(self.root, f, "--inventory-only"), 0)
        summary = self.summary()
        self.assertEqual((summary["records"], summary["unique_shaders"]), (3, 2))
        self.assertEqual(summary["checks"]["decode"], {"skipped": 2})
        self.assertFalse(list(self.out.glob("*.bin")))
        self.assertFalse(list(self.root.glob(".shader-analysis-*")))

    def test_existing_output_preserved(self):
        self.out.mkdir()
        sentinel = self.out / "summary.json"
        sentinel.write_text("keep")
        with self.assertRaises(SystemExit) as failed:
            self.invoke(self.root, "--inventory-only")
        self.assertEqual(failed.exception.code, 2)
        self.assertEqual(sentinel.read_text(), "keep")

    def test_no_eboot_as_shader(self):
        src = self.source("eboot.bin", raw(END))
        with self.assertRaises(SystemExit):
            self.invoke(src, "--stage", "compute", "--inventory-only")
        self.assertFalse(self.out.exists())

    def test_bad_inputs_are_visible(self):
        self.source("bad.pak", b"short")
        self.source("pixel-broken.bin", b"x")
        self.assertEqual(self.invoke(self.root, "--inventory-only"), 1)
        self.assertEqual(self.summary()["status"], "no_inputs")
        self.assertEqual(self.summary()["source_errors"], 2)

    def test_archive_inventory_and_integrity(self):
        try:
            audit.load_extractor(None).lz4_decoder()
        except OSError:
            self.skipTest("liblz4 is missing")
        archive = synthetic_pak()
        self.source("ok.pak", archive)
        archive[60] ^= 1
        self.source("broken.pak", archive)
        self.assertEqual(self.invoke(self.root, "--inventory-only"), 1)
        result = self.summary()
        self.assertEqual((result["records"], result["unique_shaders"]), (5, 3))
        self.assertEqual(result["stages"], {"compute": 1, "pixel": 1, "primitive": 1})
        self.assertEqual(result["status"], "partial")
        self.assertIn("checksum", self.rows("sources")[0]["detail"])

    def test_interrupted_response_is_never_a_pass(self):
        s = audit.Shader("x", "pixel", "", 4, self.root / "pixel-x.bin")
        with self.assertRaises(ValueError):
            audit.parse_probe("I\tpixel-x.bin\tSOPP\tSEndpgm\t\t1\n", [s])
        self.assertEqual(s.checks, {})

    def test_metal_unavailable_vs_rejected(self):
        self.source("pixel-a.bin", raw(END))
        def protocol(status):
            lines = ["I\tpixel-000001.bin\tSOPP\tSEndpgm\t\t1"]
            for phase in audit.CHECKS:
                state = status if phase == "metal" else "ok"
                detail = "1" if state == "ok" else "synthetic diagnostic"
                lines.append("\t".join(["R", "pixel-000001.bin", phase, state, "", "", "", "", "", detail]))
            return "\n".join(lines + ["END\tpixel-000001.bin"])
        for value, expected, rows in (("unavailable", 1, 0), ("failed", 3, 1)):
            self.out = self.root / value
            with mock.patch.object(audit.subprocess, "run",
                                   return_value=mock.Mock(returncode=0, stdout=protocol(value))):
                rc = self.invoke(self.root, "--probe", audit.sys.executable, "--fail-on-findings")
            self.assertEqual(rc, expected)
            self.assertEqual(len(self.rows("metal_compilation_failures")), rows)
            self.assertFalse(self.rows("translation_failures"))

    @unittest.skipUnless(os.access(PROBE, os.X_OK), "build shader_probe to run native tests")
    def test_actual_probe_and_nested_output(self):
        self.source("pixel-good.bin", raw(*PIXEL))
        self.source("pixel-unknown.bin", raw(0xBFFF0000, END))
        self.source("pixel-operand.bin", raw(0xBE8003D1, END))
        self.source("pixel-direct.bin", raw(0x80000000, END))
        self.source("pixel-direct-copy.bin", raw(0x80000000, END))
        rc = self.invoke(self.root, "--no-metal", "--batch-size", 2, "--fail-on-findings")
        self.assertEqual(rc, 3)
        result = self.summary()
        self.assertEqual(result["records"], 5)
        self.assertEqual(result["unique_shaders"], 4)
        self.assertEqual(result["checks"]["metal"], {"blocked": 3, "skipped": 1})
        self.assertEqual(result["checks"]["ir64"], {"blocked": 2, "ok": 2})
        self.assertEqual(self.rows("unsupported_instructions")[0]["opcode"], "127")
        self.assertIn("209", self.rows("unsupported_operands")[0]["detail"])
        self.assertEqual(len(self.rows("translation_failures")), 3)
        self.assertEqual(self.rows("direct_opcode_candidates")[0]["opcode"], "SAddU32")
        direct = next(r for r in self.rows("rejected_forms") if r["opcode"] == "SAddU32")
        self.assertEqual((direct["affected_unique_shaders"], direct["affected_records"]), ("1", "2"))
        self.assertFalse(list(self.root.glob(".shader-analysis-*")))

    @unittest.skipUnless(os.access(PROBE, os.X_OK), "build shader_probe to run native tests")
    def test_compute_is_ir_only(self):
        f = self.source("kernel.bin", raw(END))
        self.assertEqual(self.invoke(f, "--stage", "compute", "--no-metal"), 0)
        stats = self.summary()["checks"]
        self.assertEqual(stats["ir32"], {"ok": 1})
        self.assertEqual(stats["ir64"], {"ok": 1})
        self.assertEqual(stats["direct_msl"], {"not_applicable": 1})
        self.assertEqual(stats["metal"], {"not_applicable": 1})


if __name__ == "__main__":
    unittest.main()
