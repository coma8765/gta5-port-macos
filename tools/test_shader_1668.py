"""Generated PS5S geometry evidence. Set PS5_TEST_SHADER_PROBE to the static helper."""
import contextlib
import csv
import io
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
import zlib

import analyze_shaders as audit

PROBE = Path(os.environ.get("PS5_TEST_SHADER_PROBE", audit.DEFAULT_PROBE))
END, CODE_END, NOP = 0xbf810000, 0xbf9f0000, 0xbf800000
FRONT, BACK, LINKED = 0x120000010000, 0x230000020000, 0x340000030000


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def pair(lo, address, flags):
    return [lo, (address >> 8) & 0xffffffff, lo+1, flags | (address >> 40)]


def registration(base, stage, code, regs, flags=1 << 22, scratch=9):
    address = base + 0x800
    h = bytearray(96 + 4*len(regs) + 16)
    struct.pack_into("<II", h, 0, 0x34333231, 24)
    struct.pack_into("<Q", h, 16, base)
    struct.pack_into("<QQ", h, 32, address+96, address+len(h)-16)
    struct.pack_into("<II", h, 64, len(h), len(code))
    struct.pack_into("<H", h, 84, scratch)
    struct.pack_into("<HBBB", h, 88, 16, stage, 0, len(regs)//2)
    h[96:-16] = words(*regs)
    struct.pack_into("<I", h, len(h)-4, flags)
    return [(address, h), (base, code)]


def snapshot(resources):
    data = struct.pack("<4s4IQI", b"PS5S", 1, 1, 1, 1, 1, len(resources))
    data += struct.pack("<QI", 0x1000, 1) + words(END) + bytes(24)
    for addr, body in resources:
        data += struct.pack("<QI", addr, len(body)) + body
    return data + words(zlib.crc32(data))


def fixture(handoff=0xbefd2106, extent=20, prefix=None, back_addr=BACK):
    # Set s0 on both paths, conditionally overwrite it, then consume it in
    # the back. The branch targets the S6 handoff, now the first padding NOP.
    if prefix is None:
        prefix = [0xbe800381, 0xbf880001, 0xbe800382]
    front = words(*prefix, handoff, CODE_END) + b"barefoot" + bytes(12) + words(extent)
    back = words(0xbe810300, END, CODE_END, CODE_END)
    linked = words(*prefix, *([NOP]*(64-len(prefix)))) + back
    a = registration(FRONT, 4, front, [0x8a, 0x40000009, 0x8b, 0x4000e])
    b = registration(back_addr, 6, back, pair(0x88, back_addr, 0xab00) +
                     [0x8a, 0x1000043, 0x8b, 0x8084] + pair(0xc8, 0, 0xcd00), scratch=3)
    c = registration(LINKED, 2, linked, pair(0x88, LINKED+256, 0xab00) +
                     [0x8a, 0x41000049, 0x8b, 0x4808e] + pair(0xc8, LINKED, 0xcd00))
    return a, b, c


class Geometry(unittest.TestCase):
    def analyze(self, resources, expected_status=0):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "generated.ps5s"
            path.write_bytes(snapshot(resources))
            out = Path(temp) / "report"
            with contextlib.redirect_stdout(io.StringIO()):
                status = audit.main([str(path), "--out", str(out), "--probe", str(PROBE),
                                     "--no-metal", "--quiet"])
            def rows(name):
                with (out / (name+".csv")).open(newline="") as stream:
                    return list(csv.DictReader(stream))
            self.assertEqual(status, expected_status, rows("sources"))
            self.summary = json.loads((out / "summary.json").read_text())
            self.links = rows("geometry_links")
            self.unlinked = rows("geometry_unlinked")
            self.failures = rows("geometry_failures")
            self.records = rows("records")
            for row in rows("shaders"):
                if row["stage"] in ("gs_front", "gs_back"):
                    self.assertEqual(row["decode"], "ok")
                    for phase in ("ir32", "ir64", "direct_msl", "metal"):
                        self.assertEqual(row[phase], "not_applicable")

    def test_link(self):
        for opcode in (0xbefd2106, 0xbe802006):
            with self.subTest(opcode=opcode):
                a, b, c = fixture(opcode)
                self.analyze(b + c + a)
                self.assertEqual(self.summary["records"], 3)
                self.assertEqual(self.summary["geometry"]["linked_programs"], 1)
                self.assertEqual(self.summary["geometry"]["checks"],
                                 {"decode": {"ok": 1}, "ir32": {"ok": 1}, "ir64": {"ok": 1}})
                self.assertEqual(self.unlinked, [])
                self.assertEqual(self.failures, [])
                link, = self.links
                for role, row in zip(("back", "fused", "front"), self.records):
                    self.assertEqual(link[role+"_shader_id"], row["shader_id"])
                    self.assertEqual(link[role+"_header_offset"], row["submission_header_offset"])
                self.assertEqual((link["entry_bytes"], link["back_entry_bytes"]), ("0", "256"))
                self.assertEqual((link["rsrc1"], link["rsrc2"]), ("0x41000049", "0x4808e"))
                self.assertEqual(link["instructions"], "66")
                self.assertEqual(link["cfg_blocks"], "3")
                for phase in ("ir32", "ir64"):
                    self.assertEqual(link[phase], "ok")
                    self.assertGreaterEqual(int(link[phase+"_blocks"]), 3)

    def rejected(self, resources, reason):
        self.analyze(resources)
        self.assertFalse(self.links)
        self.assertEqual(len(self.unlinked), sum(r["stage"].startswith("gs_") for r in self.records))
        self.assertTrue(self.unlinked)
        for row in self.unlinked:
            self.assertIn(reason, row["detail"])

    def test_no_proof(self):
        a, b, c = fixture()
        for resources in (a, b, b+a, a+b):
            self.rejected(resources, "no verified")
        _, duplicate, _ = fixture(back_addr=BACK+0x1000)
        self.rejected(b+c+duplicate+a, "ambiguous")
        self.assertEqual(self.summary["duplicate_records"], 1)

    def test_no_cross_snapshot_link(self):
        a, b, c = fixture()
        with tempfile.TemporaryDirectory() as temp:
            paths = [Path(temp) / name for name in ("one.ps5s", "two.ps5s")]
            paths[0].write_bytes(snapshot(a+c))
            paths[1].write_bytes(snapshot(b))
            out = Path(temp) / "report"
            with contextlib.redirect_stdout(io.StringIO()):
                status = audit.main([*map(str, paths), "--out", str(out), "--probe", str(PROBE),
                                     "--no-metal", "--quiet"])
            self.assertEqual(status, 0)
            summary = json.loads((out / "summary.json").read_text())
            self.assertEqual(summary["geometry"]["linked_programs"], 0)
            self.assertEqual(summary["geometry"]["unlinked_allocations"], 2)

    def test_handoff_and_extents(self):
        for options, reason in [({"handoff": 0xbefd2104}, "handoff"),
                                ({"extent": 24}, "extent"), ({"extent": 19}, "extent"),
                                ({"extent": 0}, "extent")]:
            a, b, c = fixture(**options)
            self.rejected(a+b+c, reason)
        a, b, c = fixture()
        struct.pack_into("<I", a[0][1], 68, 4096)
        self.rejected(a+b+c, "extent")

    def test_control_flow(self):
        for prefix, reason in [([NOP, NOP, 0xbe8003ff], "s_setpc_b64"),
                               ([0xbe860380, NOP, NOP], "overwritten"),
                               ([0xbf82ffff, NOP, NOP], "unreachable"),
                               ([0xbf820003, NOP, NOP], "control flow")]:
            with self.subTest(reason=reason):
                self.rejected(sum(fixture(prefix=prefix), []), reason)
        a, b, c = fixture()
        c[1] = LINKED, c[1][1][:12] + words(0xbe800380) + c[1][1][16:]
        self.rejected(a+b+c, "padding")

    def test_later_ir_failure(self):
        a, b, c = fixture()
        # A decoded export with an unsupported target in the back.
        back = words(0xf80001ff, 0, END, CODE_END)
        b[1] = BACK, back
        c[1] = LINKED, c[1][1][:256] + back
        self.analyze(a+b+c)
        link, = self.links
        self.assertEqual((link["ir32"], link["ir64"]), ("failed", "failed"))
        self.assertEqual([r["phase"] for r in self.failures], ["ir32", "ir64"])
        self.assertTrue(all("unsupported EXP target" in r["detail"] for r in self.failures))

    def test_invalid_fused_entry_preserves_halves(self):
        a, b, c = fixture()
        c[0][1][132] ^= 1  # PGM_LO no longer points at the fused allocation
        self.analyze(c+a+b, expected_status=1)
        self.assertEqual(self.summary["source_errors"], 1)
        self.assertEqual(self.summary["geometry"]["unlinked_allocations"], 2)
        self.assertFalse(self.links)
        self.assertTrue(all("register pair" in r["detail"] for r in self.unlinked))

    def test_registers_and_stages(self):
        for index, field, reason in [(0, 126, "stages"), (1, 100, "entry"),
                                     (2, 100, "offset"), (2, 116, "metadata"),
                                     (2, 109, "metadata"), (0, 72, "constants")]:
            with self.subTest(index=index, field=field):
                parts = fixture()
                parts[index][0][1][field] ^= 0x40 if field == 126 else 1
                self.rejected(sum(parts, []), reason)


if __name__ == "__main__":
    unittest.main()
