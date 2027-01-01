"""Generated indexed submissions only. CTest supplies the native planner probe."""
import contextlib
import csv
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
import zlib

import analyze_gpu_submission as ag

PROBE = os.getenv("INDEXED_PREFLIGHT")
BASE, CHILD = 0x4000, 0x9000
EVENTS = [x for e in ag.EVENTS for x in (ag.EVENT, e)]
EMPTY = [ag.SH, 0, 0, 0x80000000, 0]
VALID = [ag.SH, 0x10000, 0, 0x80000000, 1]
DRAW = [0xc0042700, 3, 0x8000, 0, 3, 0]
PREFIX = [0xc0002f00, 1, 0xc0017a00, 0x20000243, 0x400]
# An opcode-shaped payload must not turn into another dispatch.
RESTORE = [0xc00c7600, 0x240] + [0]*12 + [0xc0017600, 0x2b, ag.GRID, 0xc0017600, 0x8c, 13]
BANK = [0xc00e7600, 0x240] + [7]*8 + [0, 0, ag.GRID, 0, 0x30000, 0]
OTHER = BANK[:10] + [0x20000, 16 << 16, 3, 0x4dfac] + BANK[14:]
GFX = [0xc01e7600, 0xc] + [4]*30 + [0xc0087600, 0x8c] + [6]*8
TAIL = [ag.RELEASE, 0x528, 0x60000000, 0xe000, 0, 0, 0, 0,
        ag.RELEASE, 0x528, 0x40000000, 0xe008, 0, 7, 0, 0]
GRID = [ag.GRID, 16, 16, 1, 0x41]


def scratch(addr):
    return [ag.SCRATCH] + [0]*9 + [
        0xc0055000, 0x40000000, 0, 0, addr, 0, 4,
        ag.RELEASE, 0x514, 0x20000000, addr, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, addr, 0xc0053c00, 0x13, addr, 0, 1, 0xffffffff, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        ag.ACQUIRE, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x103e0]


def seal(data):
    return data + struct.pack("<I", zlib.crc32(data))


def encode(w, snapshots=()):
    b = struct.pack("<4s4IQI", b"PS5S", 1, 2, 1, 3, 0x100, len(snapshots))
    b += struct.pack(f"<QI{len(w)}I", BASE, len(w), *w) + bytes(24)
    for addr, data in snapshots:
        b += struct.pack("<QI", addr, len(data)) + data
    return seal(b)


def link(w, cut, child=CHILD):
    return struct.pack("<14I", ag.JUMP, 1, 0, 0, 0, 0, 0, 0, child, 0, len(w)-cut, 0, 0, 0)


def terminal(gap=RESTORE, more=False):
    w = PREFIX + DRAW + EVENTS
    cut = len(w)
    w += gap + scratch(CHILD + 4*(len(gap)+1))
    if more:
        w += RESTORE[:14] + GRID + [ag.EVENT, 0x407, ag.ACQUIRE, 0, 0xffffffff, 0xff, 0, 0, 0x19, 0x103c0]
        w += DRAW + EVENTS
        w += scratch(CHILD + 4*(len(w)-cut+1))
    return w + TAIL, cut


def capture_layout(control):
    # A structurally valid dispatch before the first draw. The planner
    # does not run the resource snapshotter's compute layout check.
    w = VALID + RESTORE[:14] + GRID
    w += [ag.EVENT, 0x407, ag.ACQUIRE, 0, 0xffffffff, 0xff, 0, 0, 0x19, 0x103c0]
    w += PREFIX + DRAW + EVENTS
    w += scratch(BASE + 4*(len(w)+1)) + TAIL
    return encode(w, [(VALID[1], struct.pack("<II", 0x213, control))])


def paired(gap=(), reload=(), linked=False):
    # Shift the barrier relative to the compact fixture below.
    w = GFX + PREFIX + DRAW + VALID + BANK + EVENTS
    cut = len(w)
    w += list(gap)
    start = CHILD + 4*(len(w)-cut) if linked else BASE + 4*len(w)
    return w + scratch(start+4) + list(reload) + GRID + TAIL, cut


def interrupted_pair():
    """Generated 24-packet reproducer for #1538. All addresses are synthetic."""
    setup = [0xc0002f00, 1, 0xc0012600, 0x8000, 0, 0xc0001300, 6, 0xc0017a00, 0x20000243, 0x400]
    draw = [0xc0033500, 6, 0, 6, 0]
    root = setup + draw + VALID[:4] + [10] + BANK + EVENTS
    gap = EMPTY + BANK + GFX
    body = gap + scratch(CHILD + 4*(len(gap)+1)) + OTHER + GRID
    return root + body, len(root)


def write_synthetic(folder):
    w, cut = interrupted_pair()
    folder.mkdir(mode=0o700, parents=True, exist_ok=False)
    (folder/"frame.ps5s").write_bytes(encode(w))
    (folder/"link.bin").write_bytes(link(w, cut))


def inspect(w, cut=None):
    return ag.analyze(encode(w), link=link(w, cut) if cut else None)[0]


def codes(r):
    return {x["code"] for x in r["findings"]}


class PacketTests(unittest.TestCase):
    def test_terminal_control(self):
        w, cut = terminal()
        r = inspect(w, cut)
        self.assertTrue(r["boundary"]["terminal_restore_shape"])
        self.assertEqual(r["counts"]["dispatches"], 0)
        self.assertEqual(codes(r), set())
        self.assertTrue(r["scratch"][0]["physical_match"])
        self.assertFalse(r["scratch"][0]["flat_match"])

    def test_each_blocker_in_isolation(self):
        for gap, more, expected in [
                (EMPTY+RESTORE, False, set()), (RESTORE, True, set()), ([], True, set()), ([], False, set()),
                (VALID+RESTORE, False, {"barrier_gap", "independent_route"}),
                (RESTORE+EMPTY, True, {"empty_table", "barrier_gap", "independent_route"}),
                (EMPTY+EMPTY, False, {"empty_table", "barrier_gap", "independent_route"})]:
            with self.subTest(empty=(gap[:5] == EMPTY), more=more, size=len(gap)):
                w, cut = terminal(gap, more)
                self.assertEqual(codes(inspect(w, cut)), expected)

    def test_paired_gap_and_rebind(self):
        w, cut = paired(EMPTY + BANK + GFX, OTHER, True)
        r = inspect(w, cut)
        self.assertEqual(r["barriers"][0]["gap_words"], 63)
        self.assertTrue(all(item["identical"] for item in r["barriers"][0]["gap"][1:]))
        self.assertFalse(r["first_pair"]["reload"]["identical"])
        self.assertEqual(r["first_pair"]["dispatch"], cut+126)
        self.assertEqual(r["dispatch_shapes"], {"delayed_14": 1})
        self.assertFalse(codes(r))
        self.assertIn("dispatch_binding", codes(inspect(paired(EMPTY, [0xc0107600, 0x240]+[1]*16)[0])))
        self.assertEqual(codes(inspect(paired()[0])), set())

    def test_fragment(self):
        w, cut = interrupted_pair()
        self.assertEqual((len(w), len(ag.packets(w)), cut), (175, 24, 44))
        r = inspect(w, cut)
        self.assertEqual(r["counts"]["dispatches"], 1)
        pair = r["first_pair"]
        self.assertEqual((pair["scratch_end_exclusive"], pair["dispatch"]), (154, 170))
        update = pair["reload"]
        self.assertEqual(update["changed_slots"], [8, 9, 10, 11])
        self.assertFalse(update["previous_copy_constants_shape"])
        self.assertTrue(update["copy_constants_shape"])
        self.assertFalse(codes(r))
        self.assertEqual(r["table_coverage"]["empty_restore"], 1)
        self.assertTrue(r["boundary"]["independent_route_shape"])
        self.assertIn("changes slots 8, 9, 10, 11", ag.report(r))

    def test_clean_delayed_and_leading_grids(self):
        for n in (14, 16):
            bank = [0xc0007600 | n << 16, 0x240] + [5]*n
            w = VALID + bank + EVENTS
            w += scratch(BASE + 4*(len(w)+1)) + GRID
            self.assertEqual(inspect(w)["dispatch_shapes"], {f"delayed_{n}": 1})
        w = VALID + bank + GRID + VALID + bank + EVENTS
        w += scratch(BASE + 4*(len(w)+1)) + GRID
        self.assertEqual(inspect(w)["dispatch_shapes"], {"leading_16": 1, "delayed_16": 1})

    def test_independent_direct_grids(self):
        def direct(n):
            return [0xc0007600 | n << 16, 0x240] + [ag.GRID]*n + [ag.GRID, 2, 1, 1, 0x41]

        w = VALID + direct(14) + EVENTS
        w += scratch(BASE + 4*(len(w)+1))
        w += VALID + direct(8) + VALID + direct(4) + VALID + direct(4) + VALID
        event = len(w)
        w += [ag.EVENT, 0x2c, ag.ACQUIRE, 0x4000, 0xfffffffe, 0xff, 1, 0, 0x19, 0]
        w += direct(8) + VALID + direct(12)
        self.assertEqual(inspect(w)["dispatch_shapes"],
                         {"direct_14": 1, "direct_8": 2, "direct_4": 2, "direct_12": 1})
        w[event+1] = 0x410
        self.assertIn("dispatch_binding", codes(inspect(w)))

    def test_compute_control_from_captured_pairs(self):
        for control, status in [(0x90, "buffer"), (0xb9c, "copy"), (0xb98, "image"), (0x88, "unsupported")]:
            r, _ = ag.analyze(capture_layout(control))
            self.assertEqual(r["dispatches"][0]["layout"],
                             dict(status=status, resource2=control, control_packet=0, program_pair=False, user_slots=12, last_gap=None))
            self.assertEqual([f["code"] for f in r["findings"]],
                             ["unsupported_indexed_compute_layout"] if status == "unsupported" else [])
        other_queue = bytearray(capture_layout(0x88))
        struct.pack_into("<I", other_queue, 12, 2)
        r, _ = ag.analyze(seal(other_queue[:-4]))
        self.assertNotIn("unsupported_indexed_compute_layout", codes(r))
        # A subrange of one captured resource can supply a whole SH table.
        # Resolve duplicate register writes in order. Ignore payload lookalikes.
        table = struct.pack("<6I", 0x213, 0x88, 0x213, 0x90, 0x213, 0x88)
        r, _ = ag.analyze(encode(VALID[:-1]+[2]+GRID, [(VALID[1]-8, table)]))
        self.assertEqual(r["dispatches"][0]["layout"]["status"], "unsupported")
        r, _ = ag.analyze(encode(VALID[:-1]+[2]+GRID, [(VALID[1], table)]))
        self.assertEqual(r["dispatches"][0]["layout"]["status"], "buffer")

    def test_contiguous_table_coverage(self):
        addr = VALID[1]
        # Ten pairs. The final write must override the first, even when
        # descriptors are reversed and a register or value straddles them.
        data = struct.pack("<20I", 0x213, 0x88, *range(16), 0x213, 0x90)
        words = VALID[:-1] + [10] + GRID + PREFIX + DRAW
        for cut in range(1, len(data)):
            with self.subTest(cut=cut):
                snapshots = [(addr+cut, data[cut:]+b"x"), (addr-1, b"x"+data[:cut])]
                r, _ = ag.analyze(encode(words, snapshots), require_draw=True)
                self.assertEqual(r["table_coverage"], {"covered": 1})
                self.assertEqual(r["dispatches"][0]["layout"]["resource2"], 0x90)

        snapshots = [(addr+i, data[i:i+1]) for i in reversed(range(len(data)))]
        for header in (ag.CX, ag.SH, ag.UC):
            r, _ = ag.analyze(encode([header]+words[1:], snapshots))
            self.assertEqual(r["table_coverage"], {"covered": 1})
            expected = "buffer" if header == ag.SH else "unknown"
            self.assertEqual(r["dispatches"][0]["layout"]["status"], expected)

    def test_compute_evidence_gaps(self):
        control = [0xc0017600, 0x213, 0x88]
        child = [0xc0023f01, 0x12000, 0, 0x0f200004]
        for gap in (VALID, EMPTY, child, [0xc0001200, 0]):
            r = inspect(control + gap + RESTORE[:14] + GRID)
            layout = r["dispatches"][0]["layout"]
            self.assertEqual((layout["status"], layout["last_gap"]), ("unknown", len(control)))
            self.assertNotIn("unsupported_indexed_compute_layout", codes(r))
        r = inspect(VALID + RESTORE[:14] + GRID)
        self.assertEqual(r["dispatches"][0]["layout"]["status"], "unknown")
        self.assertIn("unknown for 1 of 1", ag.report(r))
        # Neither a complete prefix nor bytes in another submission fill a gap.
        addr = VALID[1]
        data = struct.pack("<II", 0x213, 0x88)
        words = control + VALID[:-1] + [2] + GRID
        for snapshots in ([(addr, data)], [(addr+8, data)],
                          [(addr, data), (addr+9, data)], [(addr, data+data[:-1])]):
            r, _ = ag.analyze(encode(words, snapshots))
            self.assertEqual(r["table_coverage"], {"not_captured": 1})
            layout = r["dispatches"][0]["layout"]
            self.assertEqual((layout["status"], layout["last_gap"]), ("unknown", len(control)))
        with self.assertRaisesRegex(ValueError, "Overlap"):
            ag.analyze(encode(VALID+GRID, [(VALID[1], data), (VALID[1]+4, bytes(8))]))

    def test_compute_control_precedence_and_table_budget(self):
        data = struct.pack("<II", 0x213, 0x90)
        direct = [0xc0017600, 0x213, 0x88]
        r, _ = ag.analyze(encode(VALID+direct+GRID+VALID+GRID, [(VALID[1], data)]))
        self.assertEqual([(g["layout"]["status"], g["layout"]["control_packet"]) for g in r["dispatches"]],
                         [("unsupported", 5), ("buffer", 13)])
        # Every CX, UC and SH reference costs table bytes, even on a repeated
        # address. An over-budget capture cannot reach a later direct override.
        table = VALID[:-1]+[0x2000]
        w = ([ag.CX]+table[1:])*15 + table + GRID + [ag.UC]+table[1:] + direct + GRID
        r, _ = ag.analyze(encode(w, [(VALID[1], data[:3]), (VALID[1]+3, data[3:]+bytes(65536-8))]))
        self.assertEqual([g["layout"]["status"] for g in r["dispatches"]], ["buffer", "unknown"])
        self.assertNotIn("unsupported_indexed_compute_layout", codes(r))

    def test_compute_program_only_evidence(self):
        pair = [0xc0027600, 0x20c, 9, 1]
        bank = [0xc0107600, 0x240] + [ag.GRID]*16
        for value in (0xa0, 0xba0):
            control = [0xc0017600, 0x213, value]
            for prefix, status in [(control, "unsupported"), (control+bank, "unsupported"),
                                   (control+pair+BANK, "unsupported"), (control+pair+bank, "program_only"),
                                   (VALID+control+bank, "unknown"), (VALID+control+pair+bank, "program_only")]:
                r = inspect(prefix+GRID)
                self.assertEqual(r["dispatches"][0]["layout"]["status"], status)
                self.assertEqual("unsupported_indexed_compute_layout" in codes(r), status == "unsupported")

    def test_compute_feedback_exemption(self):
        for gap, expected in [([], "feedback"), (EMPTY, "unsupported")]:
            w, _ = paired(gap)
            r, _ = ag.analyze(encode(w, [(VALID[1], struct.pack("<II", 0x213, 0x88))]))
            self.assertEqual(r["dispatches"][0]["layout"]["status"], expected)
            self.assertEqual("unsupported_indexed_compute_layout" in codes(r), expected == "unsupported")

    def test_bad_sync(self):
        for slot in [1, 10+1, 17+3, 25+8, 39+7]:
            w, cut = terminal()
            w[cut + len(RESTORE) + slot] ^= 2
            self.assertIn("scratch_fields", codes(inspect(w, cut)))
        w, cut = terminal()
        w[cut+len(RESTORE)+1] = 1
        self.assertEqual(codes(inspect(w, cut)), set())
        w[cut+len(RESTORE)+1:cut+len(RESTORE)+3] = [0, 1]
        self.assertIn("scratch_address", codes(inspect(w, cut)))

    def test_hint_never_manufactures_child_address(self):
        w, cut = terminal()
        r, _ = ag.analyze(encode(w), root_words=cut+14)
        self.assertIsNone(r["scratch"][0]["physical_match"])
        self.assertIn("split_scratch", codes(inspect(w, cut+len(RESTORE)+10)))
        r, _ = ag.analyze(encode(w), link=link(w, cut, CHILD+0x1000))
        self.assertIn("scratch_address", codes(r))

    def test_negative_shapes(self):
        w, cut = terminal()
        for slot, value, code in [(cut-3, 0x410, "event_order"), (cut+15, 0x2c, "outside_user_bank"),
                                   (-1, 1, "release_fields"), (9, (1 << 24)+1, "draw_budget")]:
            bad = w.copy()
            bad[slot] = value
            self.assertIn(code, codes(inspect(bad, cut)))
        w, _ = paired()
        w[-20] = 0
        self.assertIn("dispatch_fields", codes(inspect(w)))
        self.assertIn("scratch_fields", codes(inspect([ag.SCRATCH] + [0]*9)))

    def test_table_rules(self):
        self.assertIn("empty_table", codes(inspect(EMPTY)))
        self.assertFalse(codes(inspect([ag.CX] + EMPTY[1:])))
        self.assertIn("invalid_table", codes(inspect(VALID[:-1] + [0x4000])))
        for addr in (VALID[1]+1, (1 << 48)-4):
            words = [ag.SH, addr & 0xffffffff, addr >> 32, 0x80000000, 1]
            r, _ = ag.analyze(encode(words, [(addr, bytes(3)), (addr+3, bytes(5))]))
            self.assertEqual(r["table_coverage"], {"invalid": 1})
        r, _ = ag.analyze(encode(VALID, [(0x10000, bytes(8))]))
        self.assertEqual(r["table_coverage"]["covered"], 1)

    def test_input_validation(self):
        w, cut = terminal()
        data = encode(w)
        for bad in (data[:-1], data[:-4] + bytes(4), encode([ag.SH]), encode([0, 1]),
                    encode(w, [(BASE, bytes(4))]), seal(data[:-4] + b"junk"),
                    seal(data[:40] + struct.pack("<I", 65537) + data[44:-4])):
            with self.assertRaises(ValueError):
                ag.analyze(bad)
        for bad_link in (b"", link(w, cut+1), link(w, cut, BASE), bytes(56)):
            with self.assertRaises(ValueError):
                ag.analyze(data, link=bad_link)
        with self.assertRaises(ValueError):
            ag.analyze(data, root_words=14)

    def test_auto_draw_does_not_use_indexed_checks(self):
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stderr(io.StringIO()) as err:
            path = Path(tmp)/"auto.ps5s"
            path.write_bytes(encode([0xc0012d00, 3, 2]))
            with self.assertRaises(SystemExit) as e:
                ag.main([str(path), "--out", str(Path(tmp)/"out")])
            self.assertEqual(e.exception.code, 2)
            self.assertIn("No indexed draw", err.getvalue())
            self.assertFalse((Path(tmp)/"out").exists())

    def test_cli_reports_and_overwrite_protection(self):
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            w, cut = paired(EMPTY + BANK + GFX, OTHER, True)
            src, out = Path(tmp)/"fixture.ps5s", Path(tmp)/"report"
            w[cut+3] ^= 1
            src.write_bytes(encode(w))
            args = [str(src), "--root-words", str(cut+14), "--out", str(out), "--strict"]
            self.assertEqual(ag.main(args), 1)
            result = json.loads((out/"analysis.json").read_text())
            with (out/"packets.csv").open() as f:
                rows = list(csv.DictReader(f))
            self.assertEqual(len(rows), result["counts"]["packets"])
            self.assertIn("invalid_table", (out/"packets.csv").read_text())
            self.assertIn("barrier_gap", (out/"report.md").read_text())
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as e:
                ag.main(args)
            self.assertEqual(e.exception.code, 2)
            self.assertEqual(src.read_bytes(), encode(w))


@unittest.skipUnless(PROBE, "Set INDEXED_PREFLIGHT to the built probe")
class PlannerTests(unittest.TestCase):
    def test_static_guard_beyond_planner(self):
        data = capture_layout(0x88)
        self.assertEqual([c["status"] for c in ag.run_probe(Path(PROBE), data)], ["ok", "ok"])
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()) as output:
            src = Path(tmp)/"frame.ps5s"
            src.write_bytes(data)
            self.assertEqual(ag.main([str(src), "--probe", PROBE, "--strict"]), 1)
            self.assertIn("| 19 | follow-on | unsupported_indexed_compute_layout |", output.getvalue())

    def test_fragment_preflight(self):
        w, cut = interrupted_pair()
        # The child label cannot be justified by the flat projection.
        row = ag.run_probe(Path(PROBE), encode(w))[0]
        self.assertEqual((row["status"], row["word"]), ("rejected", 107))
        runs = ag.run_probe(Path(PROBE), encode(w), link(w, cut))
        self.assertEqual([x["status"] for x in runs], ["ok"]*3)
        for at in (cut+1, cut+2, cut+3, cut+4):
            bad = w.copy()
            bad[at] ^= 1
            self.assertEqual(ag.run_probe(Path(PROBE), encode(bad), link(bad, cut))[0]["status"], "rejected")

    def test_generated_cli(self):
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            folder, out = Path(tmp)/"fixture", Path(tmp)/"results"
            write_synthetic(folder)
            with self.assertRaises(FileExistsError):
                write_synthetic(folder)
            rc = ag.main([str(folder/"frame.ps5s"), "--strict", "--link", str(folder/"link.bin"),
                          "--probe", PROBE, "--out", str(out)])
            self.assertEqual(rc, 0)
            report = json.loads((out/"analysis.json").read_text())
            self.assertEqual([x["status"] for x in report["native"]], ["ok"]*3)
            self.assertEqual(report["dispatches"][0]["word"], 170)
            self.assertFalse(report["findings"])

    def test_cli_with_physical_link(self):
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            src, physical, out = (Path(tmp)/name for name in ("frame.ps5s", "link.bin", "output"))
            w, cut = terminal()
            src.write_bytes(encode(w))
            physical.write_bytes(link(w, cut))
            rc = ag.main([str(src), "--strict", "--link", str(physical),
                          "--probe", PROBE, "--out", str(out)])
            self.assertEqual(rc, 0)
            runs = json.loads((out/"analysis.json").read_text())["native"]
            self.assertEqual([r["mode"] for r in runs],
                             ["compiler_tail", "linked_preliminary", "linked_resource_scan"])

    def test_link_checks(self):
        for gap, more, ok in [(RESTORE, False, True), (EMPTY+RESTORE, False, True),
                              (RESTORE, True, True), ([], True, True), (RESTORE+EMPTY, True, False),
                              (VALID, False, False), (EMPTY+EMPTY, True, False)]:
            w, cut = terminal(gap, more)
            checks = ag.run_probe(Path(PROBE), encode(w), link(w, cut))
            self.assertEqual(checks[0]["mode"], "compiler_tail")
            if ok:
                self.assertEqual([s["status"] for s in checks], ["ok"]*3)
            else:
                self.assertEqual(checks[0]["reason"], "unsupported_indexed_segment_route")
                self.assertEqual(checks[0]["word"], cut)

    def test_paired_isolation(self):
        for gap, reload in [([], []), (EMPTY+BANK+GFX, OTHER), (BANK+GFX, OTHER), ([], OTHER)]:
            w, cut = paired(gap, reload)
            row = ag.run_probe(Path(PROBE), encode(w))[0]
            self.assertEqual(row["status"], "ok")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--write-synthetic":
        write_synthetic(Path(sys.argv[2]))
    else:
        unittest.main()
