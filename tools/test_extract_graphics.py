import csv
import hashlib
from pathlib import Path
import struct
import tempfile
import unittest

import extract_graphics as tool


def block(stage):
    header = bytearray(96)
    struct.pack_into("<II", header, 0, 0x34333231, 24)
    struct.pack_into("<II", header, 64, len(header), 16)
    header[90] = stage
    return struct.pack("<QQ", len(header), 16) + header + struct.pack("<4I", 0xBF810000, 1, 2, 3)


def record(payload):
    # A literal-only LZ4 block.
    data = bytes([0xf0, len(payload) - 15]) + payload
    return struct.pack("<I", len(data)) + data


def package(data):
    header = bytearray(53)
    digest = hashlib.sha1(data).digest()
    struct.pack_into("<QQI20s", header, 8, len(data), len(data), 0, digest)
    index = bytearray(208)
    struct.pack_into("<QQQ20s", index, 112, 0, len(data), len(data), digest)
    index.extend(tool.CACHE_NAME)
    footer = bytearray(230)
    struct.pack_into("<IIQQ", footer, 25, 0x5A6F12E1, 9, len(header) + len(data), len(index))
    return header + data + index + footer


class Extraction(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.pak = self.root / "test.pak"

    def test_package_checks(self):
        data = record(block(1))
        archive = package(data)
        self.pak.write_bytes(archive)
        self.assertEqual(tool.read_cache(self.pak), data)
        for offset in (53, 48, -205, -230 - len(tool.CACHE_NAME) - 16):
            broken = archive.copy()
            broken[offset] ^= 1
            self.pak.write_bytes(broken)
            with self.assertRaises(ValueError):
                tool.read_cache(self.pak)

    def test_reject_invalid_allocations(self):
        for offset in (0, 8, 16, 16 + 64, 16 + 68):
            broken = bytearray(block(1))
            broken[offset] ^= 1
            self.assertEqual(list(tool.records(record(broken), lambda _: broken)), [])
        self.assertEqual(list(tool.records(record(block(0)), lambda _: block(0))), [])

    def test_compute_requires_a_bounded_unrelocated_entry(self):
        header = bytearray(block(0)[16:-16])
        header.extend(struct.pack("<4I", 0x20c, 0, 0x20d, 0))
        struct.pack_into("<I", header, 64, len(header))
        struct.pack_into("<Q", header, 32, 64)
        header[92] = 2
        payload = bytearray(struct.pack("<QQ", len(header), 16) + header + block(0)[-16:])

        def scan(data, enabled=True):
            encoded = record(data)
            return list(tool.records(encoded, lambda b: data if b == encoded[4:] else b"",
                                     include_compute=enabled))

        self.assertFalse(scan(payload, False))
        self.assertEqual(scan(payload), [(0, 4, header, block(0)[-16:])])
        for offset in (16, 32, 92, 96, 100, 104, 108, 112):
            broken = payload.copy()
            broken[16+offset] ^= 1
            self.assertFalse(scan(broken), offset)

    def test_both_stages(self):
        try:
            unpack = tool.lz4_decoder()
        except OSError:
            self.skipTest("liblz4 unavailable")
        data = b"".join(record(block(stage)) for stage in (0, 1, 2))
        output = self.root / "private"
        self.assertEqual(tool.extract(data, output, unpack), 2)
        with (output / "graphics-inventory.csv").open() as f:
            rows = list(csv.DictReader(f))
        self.assertEqual([r["stage"] for r in rows], ["pixel", "primitive"])
        for row in rows:
            name = row["stage"] + "-" + row["cache_record_offset"]
            self.assertEqual((output / (name + ".bin")).read_bytes(), block(1)[-16:])
            self.assertEqual(row["first_endpgm_word"], "0")
        with self.assertRaises(FileExistsError):
            tool.extract(data, output, unpack)


if __name__ == "__main__":
    unittest.main()
