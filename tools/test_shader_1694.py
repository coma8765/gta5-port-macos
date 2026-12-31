"""Generated draw evidence checks. Set PS5_TEST_SHADER_PROBE to the offline helper."""
import csv
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

from test_shader_1667 import MOV, MOV1, PACKED, END, RG, RGBA, state

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "anyps5"))
from test_archive_replay import vertex, words

PARTIAL = (MOV, 0xf8001803, 0)
ZERO = (MOV1, MOV1, PACKED, 0x101)


def registers(mode=2, mask=3, info=RG):
    return {**state(mode, info, mask, mask), 0xa318: 0x500, 0xa390: 0, 0xa3b0: 0,
            0xa1b3: 0, 0xa1b4: 0, 0xa1b6: 0}


def snapshot(code, draws, varying=False):
    resources = []

    def program(stage, address, reg, body):
        body += bytes(-len(body) % 16)
        header = bytearray(112)
        struct.pack_into("<II", header, 0, 0x34333231, 24)
        struct.pack_into("<Q", header, 16, address)
        struct.pack_into("<Q", header, 32, address+0x1060)
        struct.pack_into("<II", header, 64, len(header), len(body))
        header[90], header[92] = stage, 2
        struct.pack_into("<4I", header, 96, reg, address >> 8, reg+1, 0)
        resources.extend([(address+0x1000, header), (address, body)])

    program(1, 0x20000, 8, words(*code, END))
    commands = []
    if varying:
        program(2, 0x30000, 0xc8, vertex()[:-4] + words(0xf800020f, 0x09080908, END))
        commands.extend([0xc0027600, 0xc8, 0x300, 0])
    for regs in draws:
        commands.extend([0xc0027600, 8, regs.get(8, 0x200), 0])
        for reg, value in regs.items():
            if reg != 8:
                commands.extend([0xc0016900, reg-0xa000, value])
        commands.extend([0xc0012d00, 3, 2])
    data = struct.pack("<4s4IQI", b"PS5S", 1, 1, 1, 1, 4, len(resources))
    data += struct.pack("<QI", 0x10000, len(commands)) + words(*commands) + bytes(24)
    for addr, payload in resources:
        data += struct.pack("<QI", addr, len(payload)) + payload
    return data + words(zlib.crc32(data))


class PixelDrawTest(unittest.TestCase):
    def check_draws(self, code, *draws, varying=False, error=None, trailing=None):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "draw.ps5s"
            path.write_bytes(snapshot(code, draws, varying))
            out = path.parent / "out"
            result = subprocess.run([sys.executable, "-B", HERE / "analyze_shaders.py",
                                     "--probe", os.environ["PS5_TEST_SHADER_PROBE"], "--no-metal",
                                     "--pixel-draws", "--out", out, path], capture_output=True)
            self.assertEqual(result.returncode, int(bool(error)), result.stderr)

            def rows(name):
                with (out / (name + ".csv")).open() as stream:
                    return list(csv.DictReader(stream))

            if error:
                self.assertIn(error, rows("sources")[0]["detail"])
                self.assertEqual(len(rows("shaders")), len(draws))
                return
            self.assertNotIn("ArchivePixelOut", "".join(p.read_text() for p in out.iterdir()))
            pixels = [r for r in rows("shaders") if r["stage"] == "pixel"]
            self.assertEqual(len(pixels), len(draws)+1, rows("sources"))
            self.assertEqual(len({r["sha256"] for r in pixels}), 1)
            self.assertEqual(len({r["layout"] for r in rows("records") if r["stage"] == "pixel"}), len(pixels))
            errors = {r["shader_id"]: r for r in rows("translation_failures") if r["phase"] == "direct_msl"}
            if trailing:
                self.assertEqual(errors[pixels[1]["shader_id"]]["opcode"], trailing)
            return [r["export_mode"] or errors[r["shader_id"]]["detail"] for r in pixels]

    def test_same_allocation(self):
        raw, rg, ar = self.check_draws(PARTIAL, registers(), registers(3, 9, RGBA))
        self.assertIn("partial export at byte 4", raw)
        self.assertEqual(rg, "requested 2 write_mask 3")
        self.assertEqual(ar, "requested 3 write_mask 9")

    def test_evidence(self):
        for reg, reason in [(0xa1c5, "render state"), (0xa31c, "attachment"),
                            (0xa390, "attachment"), (0xa1b6, "interpolation")]:
            regs = registers()
            del regs[reg]
            self.assertIn(reason, self.check_draws(PARTIAL, regs)[1])
        self.check_draws(PARTIAL, registers(), {**registers(), 8: 0x201}, error="unmatched pixel program")
        self.assertIn("masks disagree", self.check_draws(PARTIAL, registers(3))[1])
        self.assertIn("destination channels", self.check_draws(PARTIAL, registers(3, 9, RG))[1])
        self.assertIn("shader mask", self.check_draws(PARTIAL, registers(0x22))[1])

    def test_swapped_alpha(self):
        regs = registers(3, 9, 5 << 2 | 7 << 8 | 1 << 11)
        regs[0xa08e] = 8
        self.assertEqual(self.check_draws(PARTIAL, regs)[1], "requested 3 write_mask 2")

    def test_packed(self):
        raw, half, norm = self.check_draws(ZERO, registers(4, 15, RGBA), registers(5, 15, 12 << 2))
        self.assertIn("packed export at byte 8", raw)
        self.assertEqual(half, "requested 4 write_mask 15")
        self.assertEqual(norm, "requested 5 write_mask 15")
        typed = (MOV, 0x5e000100, MOV1, PACKED, 0x100)
        raw, half, mismatch = self.check_draws(typed, registers(4, 15, RGBA), registers(5, 15, 12 << 2))
        self.assertEqual(raw, "inferred 4")
        self.assertEqual(half, "requested 4 write_mask 15")
        self.assertIn("packing/format mismatch", mismatch)

    def test_trailing_store(self):
        raw, draw = self.check_draws((*ZERO, 0xe0102000, 0x80020404), registers(4, 15, RGBA),
                                      trailing="BufferStoreFormatX")
        self.assertIn("packed export at byte 8", raw)
        self.assertIn("at byte 16", draw)

    def test_interpolation(self):
        code = (0xbefc0300, 0xc8120002, 0xf800180f, 0x04040404)
        regs = {**registers(9, 15, RGBA), 0xa1b6: 1, 0xa191: 1024, 0xa1b3: 2, 0xa1b4: 2}
        _, ok, stale = self.check_draws(code, regs, {**regs, 0xa191: 1025}, varying=True)
        self.assertEqual(ok, "requested 9 write_mask 15")
        self.assertIn("interpolation route", stale)


if __name__ == "__main__":
    unittest.main()
