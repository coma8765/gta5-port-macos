"""Synthetic switches and immutable virtual receivers. No training data."""
from functools import partial
from pathlib import Path
from struct import pack
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import inventory
from arm_static import discover
from arm_tables import ranges, targets

BASE = 0x1000
TABLE = 128
OBJECT = 96
FIRST, SECOND, EXTRA = 48, 56, 64


def image(code):
    data = bytearray(b'\xcc' * 192)
    data[:len(code)] = code
    for target in FIRST, SECOND, EXTRA:
        data[target:target+3] = bytes.fromhex('31 c0 c3')
    return data


def switch(relative=True, guard='48 83 ff 03 77', prefix='', between='',
           entries=(FIRST, SECOND, FIRST, 256, EXTRA)):
    tail = bytes.fromhex('48 63 04 ba 48 01 d0 ff e0' if relative else 'ff 24 fa')
    head = bytes.fromhex(prefix + ' ' + guard)
    gap = bytes.fromhex(between)
    if guard:
        head += bytes([len(gap) + 7 + len(tail)])
    head += gap + bytes.fromhex('48 8d 15')
    data = image(head + pack('<i', TABLE - len(head) - 4) + tail + b'\xc3')
    for i, offset in enumerate(entries):
        entry = pack('<i', offset - TABLE) if relative else pack('<Q', BASE + offset)
        start = TABLE + i * len(entry)
        data[start:start+len(entry)] = entry
    return data


def virtual(override=False, call='ff 50 08'):
    data = image(bytes.fromhex('48 8d 3d') + pack('<i', OBJECT - 7) +
                 bytes.fromhex('48 8b 07 ' + call + ' c3'))
    data[OBJECT:OBJECT+8] = pack('<Q', BASE + TABLE + 16 * override)
    data[TABLE:TABLE+32] = pack('<4Q', BASE + EXTRA, BASE + FIRST, BASE + EXTRA, BASE + SECOND)
    return data


class Dispatch(unittest.TestCase):
    def starts(self, data, readonly=(), **kwargs):
        provider = partial(targets, readonly=readonly)
        rows = discover(data, BASE, BASE, providers=(provider,), **kwargs)
        return {r['pc']-BASE for r in rows if {'jump-table', 'virtual-slot'}.intersection(r['sources'])}

    def test_negative_duplicate_hole_and_exclusive_absolute_bound(self):
        for data in (switch(), switch(False, '48 83 ff 04 73')):
            self.assertEqual(self.starts(data), {FIRST, SECOND})
        mixed = switch(entries=(FIRST, 1, TABLE, SECOND))
        self.assertEqual(self.starts(mixed), {FIRST, SECOND})
        self.assertEqual(self.starts(switch(False)[:TABLE+31]), set())

    def test_recursive_switches_stop_at_shared_round_limit(self):
        # Each row group exposes exactly one further guarded switch.
        data = b''.join(switch(entries=(192,)*4) for _ in range(10))
        stats = {}
        self.assertEqual(self.starts(data, stats=stats), {192*i for i in range(1, 9)})
        self.assertEqual(stats['capped'], 1)

    def test_guard_proof(self):
        for guard in ('', '48 83 ff 03 7f', '83 ff 03 77', '48 81 ff 00 01 00 00 77'):
            self.assertFalse(self.starts(switch(guard=guard)))
        self.assertFalse(self.starts(switch(between='31 ff')))
        self.assertFalse(self.starts(switch(), seeds=[(6, 'other')]))
        self.assertEqual(self.starts(switch(guard='83 fe 03 77', between='89 f7')), {FIRST, SECOND})
        self.assertFalse(self.starts(switch(guard='83 fe 03 77', between='89 c7')))

    def test_spill_must_match_pre_subtraction_value(self):
        def spilled(offset):
            return switch(guard='48 83 e8 03 77', prefix='48 89 44 24 f8',
                          between='48 8b 7c 24 ' + offset)
        self.assertEqual(self.starts(spilled('f8')), {FIRST, SECOND})
        self.assertFalse(self.starts(spilled('f0')))

    def test_separate_readonly_range_and_malformed_snapshots(self):
        data = switch()
        rx = data[:TABLE]
        self.assertFalse(self.starts(rx))
        header = pack('<QQ', BASE + TABLE, 16)
        ro = tuple(ranges(header + data[TABLE:TABLE+16]))
        self.assertEqual(self.starts(rx, ro), {FIRST, SECOND})
        for blob in (header[:8], header, pack('<QQ', 2**64-1, 1) + b'x'):
            with self.assertRaises(ValueError):
                tuple(ranges(blob))
        self.assertFalse(self.starts(switch(entries=(TABLE, TABLE, TABLE, TABLE))))
        absolute = switch(False)
        absolute[TABLE:TABLE+32] = b'\xff' * 32
        self.assertFalse(self.starts(absolute))

    def test_virtual_override_keeps_call_and_return_dynamic(self):
        for override, expected in ((False, FIRST), (True, SECOND)):
            data = virtual(override)
            self.assertEqual(self.starts(data), {expected})
            self.assertEqual(self.starts(data[:OBJECT], [(BASE+OBJECT, data[OBJECT:])]), {expected})
            rows = discover(data, BASE, BASE, providers=(targets,))
            blocks, _, observed = inventory(rows, len(rows))
            self.assertIn(BASE+13, observed)
            self.assertIn(BASE+expected, blocks)
            call = blocks[BASE][-1]
            self.assertEqual(call[0].mnemonic, 'call')
            self.assertNotIn(BASE+expected, call[2])

    def test_unknown_receiver_slot_or_target(self):
        for call in ('64 ff 50 08', 'ff 54 f8 08', 'ff 50 09', '31 c0 ff 50 08'):
            self.assertFalse(self.starts(virtual(call=call)))
        self.assertFalse(self.starts(virtual(), seeds=[(7, 'other')]))
        self.assertFalse(self.starts(virtual()[:TABLE+15]))
        self.assertFalse(self.starts(virtual()[:OBJECT+7]))
        for offset in (OBJECT, TABLE, TABLE+8):
            data = virtual()
            data[TABLE+8:TABLE+16] = pack('<Q', BASE+offset)
            self.assertFalse(self.starts(data))
        data = virtual()
        data[OBJECT:OBJECT+8] = pack('<Q', 2**64-4)
        self.assertFalse(self.starts(data))


if __name__ == '__main__':
    unittest.main()
