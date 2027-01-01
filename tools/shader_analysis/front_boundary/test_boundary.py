"""Generated relative AGC allocations for the offline inventory probe."""
from pathlib import Path
import csv
import hashlib
import struct
import subprocess
import sys
import tempfile
import unittest

PROBE = sys.argv.pop(1)
NOP, S6, END = 0xbf800000, 0xbe802006, 0xbf9f0000


def fixture(*words):
    code = struct.pack(f"<{len(words)}I", *words)
    section = b"sl00" + struct.pack("<I", 4) + bytes(8)
    trailer = b"barefoot" + bytes(8) + struct.pack("<4I", 1, len(code), 0, 12) + bytes(16)
    raw = code + bytes(-len(code) % 16) + section + trailer
    h = bytearray(112)
    h[:8] = b"1234\x18\0\0\0"
    struct.pack_into("<Q", h, 32, 64)
    struct.pack_into("<II", h, 64, len(h), len(raw))
    h[90], h[92] = 4, 2
    struct.pack_into("<4I", h, 96, 0x8a, 1, 0x8b, 2)
    return h, bytearray(raw)


class Boundary(unittest.TestCase):
    def check(self, header, code, expected=None, allocation=None):
        with tempfile.TemporaryDirectory() as tmp:
            c = Path(tmp)/"gs_front-generated.bin"
            c.write_bytes(code if allocation is None else allocation)
            result = subprocess.run([PROBE, "--no-metal", "--front-record", c], input=header+code,
                                    capture_output=True, timeout=5)
            if expected is None:
                self.assertEqual(result.returncode, 2)
                self.assertEqual(result.stdout, b"")
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            extent, pc, count = expected
            lines = result.stdout.decode().splitlines()
            self.assertEqual(lines[0], f"front {extent} {pc}")
            self.assertEqual(sum(int(line.split("\t")[-1]) for line in lines if line.startswith("I\t")), count)
            self.assertEqual(c.read_bytes(), code)

    def test_terminal(self):
        self.check(*fixture(NOP, S6), (8, 4, 2))
        self.check(*fixture(NOP, NOP, NOP, S6), (16, 12, 4))
        self.check(*fixture(NOP, 0xbefd2106, END, END), (16, 4, 2))

    def test_inventory(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            header, code = fixture(NOP, S6)
            raw = root / "unlabelled.bin"
            raw.write_bytes(code)
            record = root / "unrelated.data"
            record.write_bytes(header+code)
            digest = hashlib.sha256(header+code).hexdigest()
            proof = ["--front-record", digest, record]

            def run(name, *args, reject=False):
                out = root/name
                result = subprocess.run([sys.executable, "-B", Path(__file__).resolve().parents[2]/"analyze_shaders.py",
                                         "--probe", PROBE, "--no-metal", "--stage", "gs_front",
                                         "--out", out, raw, *args], capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 2 if reject else 0, result.stderr)
                if reject:
                    self.assertFalse(out.exists())
                    return
                with (out/"shaders.csv").open() as f:
                    row, = csv.DictReader(f)
                self.assertEqual(row["sha256"], hashlib.sha256(code).hexdigest())
                self.assertEqual(int(row["bytes"]), len(code))
                return row

            self.assertEqual(run("raw")["decode"], "failed")
            verified = run("verified", *proof)
            self.assertEqual((verified["decode"], verified["instructions"]), ("ok", "2"))
            for phase in ("ir32", "ir64", "direct_msl", "metal"):
                self.assertEqual(verified[phase], "not_applicable")
            with (root/"verified/geometry_fronts.csv").open() as f:
                row, = csv.DictReader(f)
            self.assertEqual(list(row.values()), [verified["shader_id"], digest, "8", "4"])
            other = root/"second"
            header[100] ^= 1
            other.write_bytes(header+code)
            run("stale", "--front-record", digest, other, reject=True)
            run("conflict", *proof, "--front-record", hashlib.sha256(header+code).hexdigest(), other, reject=True)
            code[-12] ^= 1
            raw.write_bytes(code)
            run("mismatch", *proof, reject=True)
            self.check(*fixture(NOP, S6), allocation=code)

    def test_rejected_programs(self):
        for words in [(NOP, NOP), (NOP, 0xbe802008), (0xbe8003ff, S6), (0xbe860380, S6),
                      (0xbf82ffff, S6), (0xbf820001, 0xbe8003ff, NOP, S6), (0, S6),
                      (S6, S6), (NOP, S6, 0), (0xbf810000, S6)]:
            with self.subTest(words=words):
                self.check(*fixture(*words))

    def test_conflicting_evidence(self):
        for offset, value in [(68, 64), (72, 1), (90, 6), (96, 0x88), (32, 0xffffffff)]:
            h, c = fixture(NOP, S6)
            struct.pack_into("<I", h, offset, value)
            self.check(h, c)
        h, c = fixture(NOP, S6)
        h.extend(struct.pack("<II", 0x8a, 2))
        struct.pack_into("<I", h, 64, len(h))
        h[92] = 3
        self.check(h, c)
        for offset, value in [(8, 1), (16, 0), (20, 0), (20, 100), (28, 1), (-48, 0), (-32, 2),
                              (-28, 0), (-28, 7), (-28, 12), (-28, 36), (-20, 17)]:
            h, c = fixture(NOP, S6)
            struct.pack_into("<I", c, offset, value)
            self.check(h, c)
        h, c = fixture(NOP, S6)
        self.check(h, c[:-16])
        self.check(h[:-8], c)
        self.check(b"", c)
        c[-40:-32] = b"barefoot"
        self.check(h, c)


if __name__ == "__main__":
    unittest.main()
