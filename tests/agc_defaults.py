"""Synthetic v13 measurements. No console logs or network required."""
import importlib.util
from pathlib import Path
import struct
import unittest

spec = importlib.util.spec_from_file_location(
    "agc_generator", Path(__file__).resolve().parents[1] / "tools" / "agc_defaults.py")
agc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(agc)

TAG = "synthetic"
PROFILE = (TAG, (2, 0, 0, 0), (5, 0, 0, 0), {0: (4, 2), 1: (1, 2)})


def fixture():
    lines = []

    def measure(name, field, value, unit="count"):
        lines.append(f"OBS|measure|{agc.PROBE}|{name}|{field}|{value:#x}|{unit}")

    def chunk(name, field, offset, data):
        lines.append(f"OBS|bytes|{agc.PROBE}|{name}|{field}|{offset}|{data.hex()}")

    measure(TAG, "count", 2)
    for i, count in enumerate(PROFILE[2]):
        measure(TAG, f"word-{32 + i * 4:#x}", count)
    for n, (key, loc, block) in enumerate([
            (7, 0x80800, (1, 20, 2, 21)),
            (8, 0x40404, (3, 22, 0xffffffff, 0xdeadbeef))]):
        chunk(TAG, "record-array", n * 12, struct.pack("<III", key, loc, 0))
        name = f"{TAG}-rec{n:03d}-id{key:#x}"
        measure(name, "loc", loc, "val")
        measure(name, "third", 0, "val")
        measure(name, "entry", 0xabcdef1234, "offset")
        measure(name, "entry-len", 16, "bytes")
        chunk(name, "entry-16b", 0, bytes([255]) * 16)
        chunk(name, "entry-bytes", 0, struct.pack("<II", *block[:2]))
        chunk(name, "entry-bytes", 8, struct.pack("<II", *block[2:]))
    return lines


class DefaultsTest(unittest.TestCase):
    def test_prefix_padding_and_relocation(self):
        records, pairs = agc.decode(fixture(), PROFILE, first=30)
        self.assertEqual(records, [(7, 0x80800, 30, 2, 4), (8, 0x40404, 32, 1, 1)])
        self.assertEqual(pairs, [(1, 20), (2, 21), (3, 22)])
        records, pairs = agc.decode(fixture(), PROFILE)
        header = agc.render(records, [], pairs)
        self.assertEqual(header, agc.render(records, [], pairs))
        self.assertIn("std::array<Pair, 3>", header)
        for forbidden in ("abcdef1234", "deadbeef", "ffffffff", TAG):
            self.assertNotIn(forbidden, header)

    def test_inconsistent_records(self):
        lines = fixture()
        for old, new in [
                ("|loc|0x80800", "|loc|0x80801"),
                ("|entry-len|0x10", "|entry-len|0x18"),
                ("|third|0x0", "|third|0x1"),
                ("|entry-bytes|8|", "|entry-bytes|4|"),
                ("|record-array|12|", "|record-array|0|"),
                ("|word-0x20|0x5", "|word-0x20|0x6"),
                ("|entry-bytes|0|01000000", "|entry-bytes|0|ffffffff")]:
            with self.subTest(old=old):
                changed = [s.replace(old, new) for s in lines]
                self.assertNotEqual(changed, lines)
                with self.assertRaises(ValueError):
                    agc.decode(changed, PROFILE)
        for changed in (lines[:-1], lines + [lines[0]]):
            with self.assertRaises(ValueError):
                agc.decode(changed, PROFILE)

    def test_unexpected_spans_and_slots(self):
        for profile in ((*PROFILE[:3], {}), (TAG, (1, 1, 0, 0), *PROFILE[2:])):
            with self.assertRaises(ValueError):
                agc.decode(fixture(), profile)

    def test_no_unpinned_input(self):
        with self.assertRaisesRegex(ValueError, "pinned"):
            agc.generate("\n".join(fixture()).encode())


if __name__ == "__main__":
    unittest.main()
