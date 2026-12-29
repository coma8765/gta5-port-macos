"""Offline reports from synthetic loader fixtures and the checkout's ARM64 compiler."""
import csv
from importlib.util import find_spec
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from native_libraries import library
from native_text import RX, callback_image, elf, self_image

ROOT = Path(__file__).resolve().parents[2]
LOADER = ROOT / "build/ps5_native_text"
sys.path.insert(0, str(ROOT / "tools"))
if __name__ == "__main__" and not find_spec("capstone"):
    sys.exit(77)

import analyze_eboot as audit
import arm_native
import arm_static


def program(code):
    image = bytearray(elf(entry=RX))
    struct.pack_into("<Q", image, 64 + 32, len(code))
    image[512:512+len(code)] = code
    return image


class EbootAudit(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.source = self.root / "standalone input.bin"
        self.out = self.root / "report"

    def invoke(self, raw, *args, failure=False):
        self.source.write_bytes(raw)
        result = subprocess.run(
            [sys.executable, "-B", audit.__file__, self.source, "--extractor", LOADER,
             "--out", self.out, *args], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(self.source.read_bytes(), raw)
        self.assertFalse(list(self.root.glob(".eboot-audit-*")))
        if failure:
            self.assertNotEqual(result.returncode, 0)
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads((self.out / "summary.json").read_text())
        self.assertEqual(json.loads(result.stdout), {"output": str(self.out), **report["totals"]})
        return report

    def table(self, name):
        with (self.out / name).open(newline="") as handle:
            return list(csv.DictReader(handle))

    def test_compiler_inventory_and_checked_exits(self):
        # XOR, VPSLLD, CPUID, UD2 and an unreachable RET. Compare against
        # the actual inventory so new lowerings automatically change the oracle.
        code = bytes.fromhex("31c0 c5f572f001 0fa2 0f0b c3")
        report = self.invoke(program(code))
        totals = report["totals"]
        base = int(report["images"][0]["rx_base"], 0)
        rows = arm_static.discover(code, base, base)
        stats = {}
        blocks, _, _ = arm_native.inventory(rows, len(rows), stats=stats)
        accepted = {i.address - base for seq in blocks.values() for i, *_ in seq}
        self.assertEqual(totals["accepted"], stats["lowered"])
        self.assertEqual(totals["rejected"], stats["unsupported"] + stats["cpuid"] + stats["ud2"])
        self.assertEqual(totals["trap_sites"], {"ud2": 1})
        self.assertEqual(totals["checked_exits"], {"cpuid": 1, "ud2": 1})
        self.assertEqual(totals["unsupported_sites"], 0)
        self.assertEqual(totals["undiscovered_bytes"], 1)
        sites = self.table("sites.csv")
        self.assertEqual([int(row["rx_offset_hex"], 16) for row in sites],
                         sorted({0, 2, 7, 9} - accepted))
        self.assertEqual(sum(int(r["rejected_sites"]) for r in self.table("forms.csv")), len(sites))
        self.assertEqual(sum(int(r["discovered_sites"]) for r in self.table("mnemonics.csv")), 4)

    def test_self(self):
        report = self.invoke(self_image())
        self.assertEqual(report["images"][0]["default"]["metadata"]["format"], "self")
        self.assertEqual(report["totals"]["decoded"], 2)

    def test_loader_selected_libraries(self):
        folder = self.root / "Media/Modules"
        folder.mkdir(parents=True)
        (folder / "guest.prx").write_bytes(library())
        (folder / "unused.prx").write_bytes(b"not selected")
        report = self.invoke(callback_image("guest", "guest"), "--libraries")
        self.assertEqual([image["name"] for image in report["images"]],
                         ["eboot.bin", "Media/Modules/guest.prx"])
        self.assertEqual(report["totals"]["decoded"], 3)

    def test_invalid_decode_is_separate(self):
        totals = self.invoke(program(b"\x90\x0f"))["totals"]
        self.assertEqual((totals["decoded"], totals["invalid_decodes"], totals["rejected"]), (1, 1, 0))
        self.assertEqual(self.table("gaps.csv")[0]["rx_start_hex"], "0x1")

    def test_indirect_call_continuation(self):
        totals = self.invoke(program(b"\xff\xd0\xc3"))["totals"]
        self.assertEqual(totals["decoded"], 2)
        self.assertEqual(totals["indirect_transfers"], 1)
        self.assertEqual(self.table("indirect.csv")[0]["mnemonic"], "call")

    def test_extended_pass_preserves_default_sites_and_budget(self):
        self.source.write_bytes(program(bytes.fromhex("90 90 0fa2 0f0b")))
        image, = audit.extract(self.source, LOADER, self.root, False)
        with patch.object(arm_static, "MAX_DECODE_ATTEMPTS", 2):
            result = audit.scan(ROOT, image, self.out, True, 1)
            self.assertEqual(arm_static.MAX_DECODE_ATTEMPTS, 2)
        self.assertTrue(result["default"]["capped"])
        self.assertEqual(result["default"]["decoded"], 2)
        self.assertEqual(result["extended"]["decoded"], 4)
        self.assertEqual(audit.summarize([result], True)[0]["rejected"], 0)
        self.assertEqual(audit.summarize([result])[0]["rejected"], 2)
        self.assertEqual({r[0] for r in result["rejected"]}, {"extra"})

    def test_invalid_inputs_leave_no_partial_report(self):
        for raw in (b"\x7fFIH", b"bad ELF"):
            self.invoke(raw, failure=True)
            self.assertFalse(self.out.exists())

    def test_existing_report_is_preserved(self):
        self.out.mkdir()
        marker = self.out / "summary.json"
        marker.write_text("original")
        self.invoke(elf(), failure=True)
        self.assertEqual(marker.read_text(), "original")


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        LOADER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
