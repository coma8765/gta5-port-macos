"""Generated PS5C requests only. Run with PS5_TEST_SHADER_PROBE pointing to a testing build."""
import csv
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib


def raw(*words):
    return struct.pack(f"<{len(words)}I", *words)


END = 0xbf810000
CALL = 0xbe842100  # s_swappc_b64 s[4:5], s[0:1]
RET = 0xbe802004   # s_setpc_b64 s[4:5]
CALLER = raw(CALL, 0xbe880306, END, 0)  # s_mov_b32 s8, s6
CALLEE = raw(0xbe8603aa, RET)          # s_mov_b32 s6, 42


def resource(address, data):
    return struct.pack("<QI", address, len(data)) + data


def program(header, code, data):
    image = bytearray(112)
    struct.pack_into("<II", image, 0, 0x34333231, 24)
    struct.pack_into("<Q", image, 16, code)
    struct.pack_into("<Q", image, 32, header + 96)
    struct.pack_into("<II", image, 64, len(image), len(data))
    image[92] = 2
    struct.pack_into("<4I", image, 96, 0x20c, code >> 8 & 0xffffffff, 0x20d, code >> 40)
    return resource(header, image) + resource(code, data)


def request(caller=CALLER, callee=CALLEE, pointer=0x4000, sequence=1, extra=b""):
    # Single direct queue shape from scoped_compute_queue_test.hpp.
    commands = raw(
        0xc0064900, 0x528, 0x60000000, 0x20000, 0, 0, 0, 0,
        0xc0027900, 0x342, 0xc8020000, 0x30000,
        0xc0079300, 0x13, 0x30000, 0, 7, 2, 0xffffffff, 0xffffffff, 25,
        0xc0017900, 0x342, 0xc8000000,
        0xc0064900, 0x528, 0x60000000, 0x20008, 0, 0, 0, 0,
        0xc0027600, 0x20c, 0x20, 0,
        0xc0027600, 0x212, 5, 4,
        0xc0017600, 0x228, 0,
        0xc0037600, 0x207, 8, 4, 1,
        0xc0027600, 0x240, pointer & 0xffffffff, pointer >> 32,
        0xc0031500, 3, 4, 5, 0x41,
        0xc0004600, 0x407,
        0xc0065800, 0, 0, 0, 0, 0, 25, 0x103e0,
        0xc0064900, 0x528, 0x40000000, 0x20010, 0, 5, 6, 0)
    count = 2 + 2 * bool(callee) + 2 * bool(extra)
    data = struct.pack("<4s4IQI", b"PS5S", 1, 2, 0x21, sequence, 0x1234, count)
    data += struct.pack("<QI", 0x10000, len(commands)//4) + commands + bytes(24)
    data += program(0x1000, 0x2000, caller)
    if callee:
        data += program(0x3000, 0x4000, callee)
    return seal(data + extra)


def seal(data):
    body = data + raw(zlib.crc32(data))
    return b"PS5C" + raw(1) + hashlib.sha256(body).digest() + body


class ComputeCalls(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.probe = Path(os.environ["PS5_TEST_SHADER_PROBE"])

    def source(self, data, name="compute-fixture.ps5c"):
        path = self.root / name
        path.write_bytes(data)
        return path

    def analyze(self, data):
        return subprocess.run([self.probe, "--no-metal", self.source(data)],
                              capture_output=True, text=True)

    def test_ir_reference(self):
        subprocess.run([self.probe, "--no-metal", "--check-compute-fixture",
                        self.source(request())], check=True)
        # Independently generated PC-relative s_call + return.
        reference = raw(0xbb040002, 0xbe880306, END, 0xbe8603aa, RET, 0xbf9f0000)
        out = subprocess.check_output([self.probe, "--no-metal", self.source(reference, "compute-ref.bin")],
                                      text=True)
        for phase in ("ir32", "ir64"):
            self.assertIn(f"\t{phase}\tok\t\t\t\t\t\t4\n", out)

    def test_identity_and_separation(self):
        paths = [self.source(request()), self.source(CALLER, "compute-raw.bin"),
                 self.source(request(callee=None, sequence=2), "missing.ps5c")]
        out = self.root / "report"
        subprocess.run([sys.executable, "-B", Path(__file__).with_name("analyze_shaders.py"),
                        "--probe", self.probe, "--no-metal", "--out", out, *paths],
                       stdout=subprocess.DEVNULL, check=True)
        report = json.loads((out / "summary.json").read_text())
        self.assertEqual((report["unique_shaders"], report["analysis_contexts"]), (1, 3))
        self.assertEqual(report["unique_shaders_with_failures"], 1)
        self.assertEqual(report["decoded_instructions"], 3)
        with (out / "compute_calls.csv").open() as stream:
            calls = list(csv.DictReader(stream))
        self.assertEqual(len(calls), 6)
        for phase in ("ir32", "ir64"):
            self.assertEqual(report["checks"][phase], {"ok": 1, "failed": 2})
            rows = {r["evidence"]: r for r in calls if r["phase"] == phase}
            self.assertEqual(set(rows), {"request", "no_dispatch", "missing_target_allocation"})
            site = rows["request"]
            self.assertEqual(site["sha256"], hashlib.sha256(CALLER).hexdigest())
            self.assertEqual(site["dispatch_sha256"], hashlib.sha256(request()[40:]).hexdigest())
            self.assertEqual(rows["no_dispatch"]["dispatch_sha256"], "")
            self.assertEqual(site["callee_sha256"], hashlib.sha256(CALLEE).hexdigest())
            self.assertEqual([site[k] for k in ("pc_bytes", "source_sgpr", "user_sgpr",
                                               "link_sgpr", "callee_bytes")], ["0", "0", "0", "4", "8"])

    def test_reject_mixed_or_invalid_resources(self):
        original = request()
        other = request(sequence=2, callee=raw(0xbe8603ab, RET))
        # Recompute PS5S CRC after splicing a different, plausible same-size
        # callee into the original request. The dispatch digest must fail.
        mixed = original[:-12] + other[-12:-4]
        mixed += raw(zlib.crc32(mixed[40:]))
        truncated = original[40:-12] + raw(RET)
        wrong_caller = bytearray(original[40:-4])
        # Queue program register no longer names the first allocation.
        struct.pack_into("<I", wrong_caller, 44 + 34*4, 0x40)
        for blob, reason in (
                (seal(wrong_caller), "wrong_compute_program"),
                (mixed, "stale_compute_request"),
                (original[:40] + other[40:], "stale_compute_request"),
                (original[:-1], "stale_compute_request"),
                (seal(truncated), "truncated_submission"),
                (request(pointer=0x5000), "unbound_compute_target"),
                (request(pointer=0x4002), "unbound_compute_target"),
                (request(extra=program(0x5000, 0x4000, CALLEE)), "overlapping_submission_buffers")):
            with self.subTest(reason=reason):
                result = self.analyze(blob)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(reason, result.stderr)

    def test_reject_invalid_control_flow(self):
        for blob, reason in (
                (request(callee=raw(RET + 2)), "another register pair"),
                (request(callee=raw(0xbe840380, RET)), "link register"),
                (request(callee=raw(0xbe8603aa)), "return extent"),
                (request(callee=CALLEE + raw(RET)), "return extent"),
                (request(callee=raw(0xbf82ffff, RET)), "cyclic"),
                (request(callee=raw(0xbf820005, RET)), "before code"),
                (request(callee=raw(CALL, RET)), "makes a call"),
                (request(caller=raw(CALL, CALL, END, 0), callee=raw(0xbe800380, RET)), "overwrite call source"),
                (request(callee=None, pointer=0x2000), "recursive"),
                (request(callee=None, pointer=0x4002), "misaligned"),
                (request(callee=None), "not statically resolvable"),
                (request(caller=raw(0xbe800383, CALL, END, 0)), "not statically resolvable")):
            with self.subTest(reason=reason):
                result = self.analyze(blob)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.count(reason), 2, result.stdout)
                for phase in ("ir32", "ir64"):
                    self.assertIn(f"\t{phase}\tfailed", result.stdout)

    def test_existing_static_call_wins(self):
        # getpc + add selects a local callee. The unrelated user pair
        # points at an invalid return which must never replace it.
        caller = raw(0xbe801f00, 0x80008c00, CALL, 0xbf820002, 0xbe8603aa, RET, END, 0)
        result = self.analyze(request(caller=caller, callee=raw(RET + 2)))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("\nC\t", result.stdout)
        for phase in ("ir32", "ir64"):
            self.assertIn(f"\t{phase}\tok", result.stdout)

    def test_sequential_calls_have_distinct_returns(self):
        result = self.analyze(request(caller=raw(CALL, CALL, END, 0)))
        self.assertEqual(result.returncode, 0, result.stderr)
        for phase in ("ir32", "ir64"):
            for pc in (0, 4):
                self.assertIn(f"\t{phase}\t{pc}\t0\t0\t4\t8\t", result.stdout)
            self.assertIn(f"\t{phase}\tok", result.stdout)

    def test_copied_register_source(self):
        # Move s[0:1] to s[2:3] before the call.
        result = self.analyze(request(caller=raw(0xbe820400, CALL + 2, END, 0)))
        self.assertEqual(result.returncode, 0, result.stderr)
        for phase in ("ir32", "ir64"):
            self.assertIn(f"\t{phase}\t4\t2\t0\t4\t8\t", result.stdout)
            self.assertIn(f"\t{phase}\tok", result.stdout)


if __name__ == "__main__":
    unittest.main()
