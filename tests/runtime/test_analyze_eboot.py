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
from native_text import DATA, RX, callback_image, elf, self_image

ROOT = Path(__file__).resolve().parents[2]
LOADER = ROOT / "build/ps5_native_text"
sys.path.insert(0, str(ROOT / "tools"))
if __name__ == "__main__" and not find_spec("capstone"):
    sys.exit(77)

import analyze_eboot as audit
import arm_entries
import arm_object
import arm_native
import arm_prebuild
import arm_static
from native_seeds import indexed_elf


def program(code):
    image = bytearray(elf(entry=RX))
    struct.pack_into("<Q", image, 64 + 32, len(code))
    image[512:512+len(code)] = code
    return image


def entry_pcs(root):
    obj = (root / "entries.o").read_bytes()
    section = arm_object.SECTION.unpack_from(obj, arm_object.HEADER.size + arm_object.SEGMENT.size)
    size, start = section[3:5]
    return [pc for pc, in arm_entries.ENTRY.iter_unpack(obj[start:start+size])]


def comparator(width):
    if width == 4:
        return bytes.fromhex("8b07 3b06 0f97c0 1c00 0fbec0 c3")
    save = bytes.fromhex("48897424d0 48897c24e8")
    compare = bytes.fromhex("488b4424e8 0fb700 488b4c24d0 0fb709 39c8")
    branch = bytes.fromhex("0f8d 06000000 b8ffffffff c3")
    return save + compare + branch + compare + bytes.fromhex("0f9fc0 0fb6c0 c3")


def comparison_image(shared=bytes.fromhex("31 c0 c3"), search=bytes.fromhex("31 c9 c3")):
    """One shared comparator and one target reachable only through bsearch."""
    raw = callback_image(names=("AEJdIVZTEmo", "NesIgTmfF0Q"))
    code = bytearray.fromhex("eb 00")  # Entry graph for worker generation.
    for arg, slot, target in (("48 8d 0d", DATA+1016, 48), ("4c 8d 05", DATA+1008, 48),
                              ("4c 8d 05", DATA+1008, 48+len(shared))):
        code += bytes.fromhex(arg)
        code += struct.pack("<i", target - len(code) - 4)
        code += bytes.fromhex("ff 15")
        code += struct.pack("<i", slot - RX - len(code) - 4)
    code += b"\xc3"
    code = code.ljust(48, b"\xcc") + shared + search
    struct.pack_into("<Q", raw, 24, RX)
    struct.pack_into("<Q", raw, 64 + 32, len(code))
    raw[512:512+len(code)] = code
    return raw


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

    def check_worker_heads(self, img, offsets, libraries=()):
        frames = []
        seeds, _ = arm_prebuild.read_seeds(img.seeds, frames=frames)
        # A compact head shares a resume target with interior instructions.
        # Check head membership before that distinction is lost in entries.o.
        with patch.object(arm_entries.Table, "add", autospec=True,
                          side_effect=arm_entries.Table.add) as add:
            arm_prebuild.generate_images(self.root / "program.hpp", img.image, img.base,
                                         img.entry, False, seeds, {}, libraries, frames=frames, extractor=LOADER)
        expected = {}
        self.assertCountEqual([call.args[1] for call in add.call_args_list],
                              [image.base for image in (img, *libraries)])
        for call in add.call_args_list:
            _, base, _, blocks, compact = call.args
            for offset in offsets:
                pc = base + offset
                self.assertIn(pc, blocks)
                expected[pc] = f"r{base}" if pc in compact else f"b{pc}"

        # Resolve the selected PCs in the combined Mach-O table. Each image
        # has its own resume symbol, even for identical instruction bytes.
        obj = (self.root / "entries.o").read_bytes()
        section = arm_object.HEADER.size + arm_object.SEGMENT.size
        data, _, relocs, count = arm_object.SECTION.unpack_from(obj, section)[4:8]
        # LC_BUILD_VERSION (24 bytes) precedes LC_SYMTAB.
        symtab = section + arm_object.SECTION.size + 24
        symbols, total, strings, _ = struct.unpack_from("<4I", obj, symtab + 8)
        for index in range(count):
            pos = index * arm_entries.ENTRY.size
            pc, addend = struct.unpack_from("<QQ", obj, data + pos)
            if pc not in expected:
                continue
            offset, flags = struct.unpack_from("<II", obj, relocs + 8 * (count - index - 1))
            self.assertEqual((offset, addend), (pos + arm_entries.RUN, 0))
            ordinal = flags & 0xffffff
            self.assertTrue(0 < ordinal < total)
            self.assertEqual(flags, arm_object.EXTERNAL_POINTER | ordinal)
            name, *_ = arm_object.SYMBOL.unpack_from(obj, symbols + ordinal * arm_object.SYMBOL.size)
            target = expected.pop(pc)
            self.assertEqual(obj[strings+name:].split(b"\0", 1)[0],
                             f"__ZN3ps53cpu10arm_native{len(target)}{target}ERNS1_7MachineE".encode())
        self.assertFalse(expected)

    def test_callback_evidence_matches_worker(self):
        self.source.write_bytes(comparison_image())
        img, = audit.extract(self.source, LOADER, self.root, False)
        snapshots = []
        discover = arm_static.discover

        def record(*args, **kwargs):
            rows = discover(*args, **kwargs)
            snapshots.append(sorted(rows, key=lambda r: r["pc"]))
            return rows

        with patch.object(arm_static, "discover", record):
            audit.discover(img, self.root / "rows")
            self.check_worker_heads(img, (48, 51))
        offline, worker = snapshots
        self.assertEqual(offline, worker)
        self.assertEqual(worker[-2]["callbacks"], (("bsearch", 48, 22), ("qsort", 48, 9)))
        self.assertEqual(worker[-1]["callbacks"], (("bsearch", 51, 35),))
        self.assertEqual(list(audit.ranges(self.root / "rows"))[-2:], [(48, 3), (51, 3)])

        entries = entry_pcs(self.root)
        owner = (self.root / "program.hpp").read_text()
        self.assertEqual(owner.count("Callback::Kind::"), 3)
        for row in offline:
            for kind, target, _ in row.get("callbacks", ()):
                ordinal = entries.index(img.base + target)
                self.assertIn(f"{{{target}, {ordinal}, 0, Callback::Kind::{kind}, 0}}", owner)

    def test_proof_batch(self):
        # Each row starts at an independent snapshot. Include the final
        # truncated prefix at the actual end of the image.
        for width in (2, 4):
            body = comparator(width)
            self.assertEqual(arm_prebuild.prove_comparators(LOADER, body, [0]), {0: width})
            for end in range(1, len(body)):
                self.assertEqual(arm_prebuild.prove_comparators(LOADER, body[:end], [0]), {0: 0})
        sign = comparator(4).replace(b"\x0f\x97", b"\x0f\x9f")
        branch = comparator(2).replace(b"\x8d\x06", b"\x8d\x07")
        store = comparator(2).replace(b"\x74\x24", b"\x74\x27")
        reverse = comparator(2).replace(b"\x39\xc8", b"\x39\xc1")
        # A return outside the proof window cannot complete the function.
        overlong = b"\x90" * 90 + comparator(2)
        data = b"".join(body.ljust(256, b"\xcc") for body in (sign, branch, store, reverse, overlong))
        offsets = list(range(0, len(data), 256))
        self.assertEqual(arm_prebuild.prove_comparators(LOADER, data, offsets), dict.fromkeys(offsets, 0))
        for malformed in (b"\x00", b"\x02\x90"):
            reply = subprocess.run([LOADER, "--prove-comparators"], input=malformed, capture_output=True)
            self.assertNotEqual(reply.returncode, 0)

    def test_callbacks_rebased_library_and_checked_target(self):
        shared = comparator(2)
        self.source.write_bytes(comparison_image(shared, comparator(4)))
        img, = audit.extract(self.source, LOADER, self.root, False)
        delta = -0x100000  # Libraries need not follow the main RX in entry order.
        slots = self.root / "lib.callbacks"
        slots.write_text("".join(f"{int(pc)+delta} {kind}\n" for pc, kind in
                                 (line.split() for line in img.callbacks.read_text().splitlines())))
        rx = self.root / "lib.image"
        target = 48 + len(shared)
        rx.write_bytes(img.image.read_bytes()[:target] + b"\x0f\x0b")
        lib = arm_prebuild.Library(img.base + delta, img.entry + delta, img.digest,
                                  rx, slots, img.tables, img.seeds)

        def generate(directory):
            directory.mkdir()
            for path in (img.callbacks, img.tables):
                (directory / path.name).write_bytes(path.read_bytes())
            header = directory / "program.hpp"
            arm_prebuild.generate_images(header, img.image, img.base, img.entry, False, (), {}, [lib],
                                         extractor=LOADER)
            return header.read_text(), entry_pcs(directory)

        owner, entries = generate(self.root / "first")
        self.assertEqual(generate(self.root / "repeat"), (owner, entries))
        self.assertEqual(owner.count("Callback::Kind::"), 6)
        for i, base in enumerate((img.base, lib.base)):
            ordinal = entries.index(base + 48)
            for kind in ("bsearch", "qsort"):
                self.assertIn(f"{{48, {ordinal}, {i}, Callback::Kind::{kind}, 2}}", owner)
        self.assertIn(f"{{{target}, {entries.index(img.base + target)}, 0, Callback::Kind::bsearch, 4}}", owner)
        self.assertNotIn(lib.base + target, entries)
        self.assertIn(f"{{{target}, Callback::no_entry, 1, Callback::Kind::bsearch, 0}}", owner)

    def test_masked_switch_reaches_analyzer_and_worker(self):
        # Append four relative slots to the generated ELF's read-only load.
        # Its existing FDE starts at RX+8. Only the switch reaches the cases.
        raw = indexed_elf()
        table = DATA + 4096 + 68
        head = bytes.fromhex("83 e7 03 48 8d 15")  # AND EDI,3 / LEA RDX,[RIP+disp]
        code = head + struct.pack("<i", table - (RX + 8 + len(head) + 4))
        code += bytes.fromhex("48 63 04 ba 48 01 d0 ff e0")
        cases = (8 + len(code), 8 + len(code) + 3)
        code += bytes.fromhex("31 c0 c3 31 c9 c3")
        raw[512:515] = bytes.fromhex("eb 00 c3")  # Minimal entry graph for worker generation.
        raw[520:520+len(code)] = code
        raw.extend(struct.pack("<4i", *(RX + pc - table for pc in cases * 2)))
        struct.pack_into("<Q", raw, 24, RX)
        struct.pack_into("<Q", raw, 64 + 32, 8 + len(code))
        struct.pack_into("<QQ", raw, 64 + 3*56 + 32, 68 + 16, 68 + 16)
        struct.pack_into("<I", raw, 1024 + 56, len(code))
        self.source.write_bytes(raw)
        img, = audit.extract(self.source, LOADER, self.root, False)
        rows = self.root / "rows"
        self.assertEqual(audit.discover(img, rows)["decoded"], 11)
        self.assertEqual(list(audit.ranges(rows))[-2:], [(pc, 3) for pc in cases])

        # Relocate a second copy as a library. Each image can spend four slots.
        delta = 0x100000
        library_tables = self.root / "library.tables"
        snapshot = bytearray(img.tables.read_bytes())
        address, = struct.unpack_from("<Q", snapshot)
        struct.pack_into("<Q", snapshot, 0, address + delta)
        library_tables.write_bytes(snapshot)
        lib = arm_prebuild.Library(img.base + delta, img.entry + delta, img.digest, img.image,
                                  img.callbacks, library_tables, img.seeds)
        with patch("arm_switches.MAX_SLOTS", 4):
            self.check_worker_heads(img, cases, [lib])
        self.assertNotIn("PS5_ARM_CALLBACKS", (self.root / "program.hpp").read_text())

        # A legacy extractor supplies the same starts without extents.
        img.seeds.write_text("elf unwind-index\n8 unwind\n")
        self.assertEqual(audit.discover(img, rows)["decoded"], 7)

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

    def test_extended_uses_current_image_budget_once(self):
        code = bytes.fromhex("90 90 0fa2 0f0b")
        report = self.invoke(program(code), "--extended")
        image, = report["images"]
        self.assertIsNone(report["compiler"]["default_limit"])
        self.assertEqual(image["default"]["budget"], len(code))
        self.assertEqual(image["default"]["decoded"], 4)
        self.assertIsNone(image["extended"])
        self.assertEqual(report["totals"], report["default_totals"])

    def test_legacy_extended_pass_preserves_default_sites_and_budget(self):
        self.source.write_bytes(program(bytes.fromhex("90 90 0fa2 0f0b")))
        image, = audit.extract(self.source, LOADER, self.root, False)
        with patch.object(arm_static, "MAX_DECODE_ATTEMPTS", 2, create=True):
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
