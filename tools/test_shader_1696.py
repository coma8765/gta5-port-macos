"""Offline split registration diagnostics using only generated allocations."""
import contextlib
import csv
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest

import test_shader_1668 as gs
from shader_analysis import geometry


class RegistrationEvidence(unittest.TestCase):
    analyze = gs.Geometry.analyze
    rejected = gs.Geometry.rejected

    def test_user_counts_and_transfer(self):
        a, b, c = gs.fixture()
        # USER_SGPR includes bit 27, copied from front even when the back differs.
        a[0][1][111] |= 8
        c[0][1][127] |= 8
        self.analyze(c+b+a)
        row, = self.links
        self.assertEqual([row[k] for k in ("front_user_sgprs", "back_user_sgprs", "user_sgprs")],
                         ["39", "2", "39"])
        self.assertEqual([row[k] for k in ("front_rsrc1", "back_rsrc1", "rsrc1")],
                         ["0x40000009", "0x1000043", "0x41000049"])
        self.assertEqual((row["handoff_bytes"], row["padding_bytes"]), ("12", "244"))
        self.assertEqual((row["ir32"], row["ir64"]), ("ok", "ok"))
        self.assertEqual(self.summary["geometry"]["half_allocations"], 2)

    def test_register_evidence(self):
        for index, offset, mask, reason in (
                (0, 108, 2, "USER_SGPR"), (2, 127, 8, "USER_SGPR"),
                (2, 116, 1, "RSRC1"), (2, 124, 1, "RSRC2"),
                (0, 104, 4, "missing GS RSRC2"), (1, 112, 4, "missing GS RSRC1"),
                (2, 96, 4, "missing GS back entry"), (2, 100, 1, "back offset")):
            with self.subTest(index=index, offset=offset):
                parts = gs.fixture()
                parts[index][0][1][offset] ^= mask
                self.rejected(sum(parts, []), reason)
                self.assertFalse(any(self.summary["geometry"]["checks"].values()))
                self.assertFalse(self.failures)

    def test_user_data_table(self):
        a, b, c = gs.fixture()
        for address, header in (b[0], c[0]):
            start = len(header)
            header.extend(bytes(64))
            struct.pack_into("<Q", header, 8, address+start)
            struct.pack_into("<I", header, 64, len(header))
            struct.pack_into("<Q", header, start, address+start+56)
            struct.pack_into("<H", header, start+44, 4)
        self.analyze(a+b+c)
        self.assertEqual(len(self.links), 1)
        struct.pack_into("<H", c[0][1], start+44, 3)
        self.rejected(a+b+c, "direct_resource_count")

    def test_padding_boundary(self):
        for count in (63, 64):
            a, b, c = gs.fixture(prefix=[gs.NOP]*count, extent=(count+2)*4)
            self.analyze(a+b+c)
            row, = self.links
            self.assertEqual(int(row["padding_bytes"]), (64-count)*4)
            self.assertEqual(row["back_entry_bytes"], "256")
        a, b, c = gs.fixture()
        c[1] = gs.LINKED, c[1][1][:252] + gs.words(0xbe800380) + c[1][1][256:]
        self.rejected(a+b+c, "padding")

    def test_missing_and_duplicate(self):
        a, b, c = gs.fixture()
        self.rejected(a+b, "fused primitive header and code")
        self.rejected(a, "missing gs_back")
        self.rejected(b+c, "missing gs_front")
        _, other, _ = gs.fixture(back_addr=gs.BACK+0x1000)
        self.rejected(a+b+c+other, "ambiguous")
        self.assertEqual(self.summary["geometry"]["half_allocations"], 3)

    def test_embedded_allocations_without_registration(self):
        records = [("sample", "", stage, stage, 16, "", "embedded_elf", i, 0, "", "")
                   for i, stage in enumerate(("gs_front", "gs_back"))]
        with tempfile.TemporaryDirectory() as temp:
            summary = geometry.report(Path(temp), records, {}, gs.audit.write_csv,
                                      gs.audit.EVENT_FIELDS, False)
            self.assertEqual(summary["half_allocations"], 2)
            self.assertEqual(summary["linked_errors"], 0)
            with (Path(temp) / "geometry_unlinked.csv").open() as stream:
                rows = list(csv.DictReader(stream))
            self.assertEqual(len(rows), 2)
            for row in rows:
                for field in ("PS5S", "fused primitive", "USER_SGPR", "0x88/0x89", "S6 handoff"):
                    self.assertIn(field, row["detail"])

    def test_separate_submissions(self):
        a, b, c = gs.fixture()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            paths = [root / name for name in ("a.ps5s", "b.ps5s")]
            for path, resources in zip(paths, (a+c, b+c)):
                path.write_bytes(gs.snapshot(resources))
            out = root / "out"
            with contextlib.redirect_stdout(io.StringIO()):
                status = gs.audit.main([*map(str, paths), "--out", str(out), "--probe", str(gs.PROBE),
                                        "--no-metal", "--quiet"])
            self.assertEqual(status, 0)
            summary = json.loads((out / "summary.json").read_text())["geometry"]
            self.assertEqual((summary["linked_programs"], summary["unlinked_allocations"]), (0, 2))
            self.assertFalse(any(summary["checks"].values()))
            with (out / "geometry_unlinked.csv").open() as stream:
                rows = list(csv.DictReader(stream))
            self.assertEqual({r["detail"] for r in rows},
                             {"missing gs_front registration", "missing gs_back registration"})


if __name__ == "__main__":
    unittest.main()
