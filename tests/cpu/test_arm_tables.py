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
           entries=(FIRST, SECOND, FIRST, 256, EXTRA), scheduled=''):
    tail = bytes.fromhex(scheduled + ' 48 63 04 ba 48 01 d0 ff e0' if relative else 'ff 24 fa')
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

    def test_zero_extended_index_spill(self):
        def spilled(copy='89 c1', store='48 89 4d f8', check='83 e8 03 77',
                    reload='48 8b 7d f8'):
            return self.starts(switch(prefix=copy+' '+store, guard=check, between=reload))

        self.assertEqual(spilled(), {FIRST, SECOND})
        self.assertEqual(spilled(store='48 89 4c 24 f8', reload='48 8b 7c 24 f8'), {FIRST, SECOND})
        self.assertFalse(spilled(copy='', store='48 89 45 f8', check='48 83 e8 03 77'))
        self.assertFalse(spilled(copy='89 d1'))  # different checked register
        self.assertFalse(spilled(copy='48 89 c1'))  # upper half unknown
        self.assertFalse(spilled(store='48 89 55 f8'))  # different saved value
        self.assertFalse(spilled(reload='48 8b 75 f8'))  # different table index
        self.assertFalse(spilled(reload='48 8b 7d f0'))  # different slot
        self.assertFalse(spilled(reload='48 8b 7c 24 f8'))  # different base
        self.assertFalse(spilled(copy='89 e9', check='83 ed 03 77'))  # SUB changes EBP
        self.assertFalse(spilled(reload='90 48 8b 7d f8'))  # intervening instruction

    def test_wide_frame_spill_needs_matching_zero_extension(self):
        def spilled(producer):
            return self.starts(switch(prefix=producer+' 48 89 45 f8', guard='48 83 e8 03 77',
                                      between='48 8b 7d f8'))
        self.assertEqual(spilled('0f b6 c1'), {FIRST, SECOND})
        self.assertFalse(spilled('0f b6 d1'))
        self.assertFalse(spilled('66 0f b6 c1'))
        self.assertEqual(spilled('8b 01'), {FIRST, SECOND})  # MOV EAX, [RCX]
        self.assertFalse(spilled('48 8b 01'))  # MOV RAX, [RCX]
        self.assertFalse(spilled('8b 11'))     # MOV EDX, [RCX]
        self.assertFalse(spilled('89 01'))     # MOV [RCX], EAX
        self.assertFalse(spilled('8b 01 66 89 c8'))  # partial alias

    def test_normalized_index_survives_independent_setup(self):
        # LEA EDI, [RCX-4] zero-extends the index for the 64-bit table load.
        def normalized(prefix):
            return switch(prefix=prefix, guard='83 ff 03 77')

        code = normalized('8d 79 fc 48 c7 c6 ff ff ff ff 45 31 c9')
        self.assertEqual(self.starts(code), {FIRST, SECOND})
        self.assertEqual(self.starts(normalized('31 cf')), {FIRST, SECOND})  # XOR EDI, ECX
        rows = discover(code, BASE, BASE, providers=(targets,))
        blocks, _, _ = inventory(rows, len(rows))
        self.assertIn(BASE + FIRST, blocks)
        self.assertIn(BASE + SECOND, blocks)
        self.assertNotIn(BASE + EXTRA, blocks)
        jump = blocks[BASE][-1][2][1]  # guard fallthrough
        self.assertEqual(blocks[jump][-1][0].mnemonic, 'jmp')
        self.assertEqual(blocks[jump][-1][2], [])  # still dynamic
        for prefix in ('48 8d 79 fc', '8d 79 fc 48 89 f7', '8d 79 fc 66 89 f7',
                       '8d 79 fc 48 0f 45 fe', '8d 79 fc 48 31 f7', '8d 71 fc 45 31 c9'):
            with self.subTest(prefix=prefix):
                self.assertFalse(self.starts(normalized(prefix)))

    def test_scheduled_switch_preserves_all_address_inputs(self):
        def scheduled(extra='', prefix='89 cf 0f 45 fe'):
            return self.starts(switch(prefix=prefix, guard='83 ff 03 77', scheduled=extra))
        # MOV EDI, ECX then CMOVNE EDI, ESI. Either path cleared the upper bits.
        self.assertEqual(scheduled('c5 fb 10 03 0f b6 33 c5 fb 5a c0'), {FIRST, SECOND})
        self.assertFalse(scheduled(prefix='0f 45 fe'))
        self.assertFalse(scheduled(prefix='89 cf 48 89 f7'))
        self.assertFalse(scheduled('66 0f b6 3b'))  # DI aliases the index
        self.assertFalse(scheduled('0f b6 13'))  # EDX aliases the table base
        self.assertFalse(scheduled('c5 fb 11 03'))  # store
        self.assertFalse(scheduled('31 ff'))  # unknown effects

    def test_immediate_bias_defines_the_checked_index(self):
        def biased(prefix):
            return self.starts(switch(prefix=prefix, guard='83 ff 03 77'))
        self.assertEqual(biased('83 c7 f8'), {FIRST, SECOND})  # ADD EDI, -8
        self.assertFalse(biased('48 83 c7 f8'))  # writes the full RDI
        self.assertFalse(biased('66 83 c7 f8'))
        self.assertFalse(biased('83 c6 f8'))  # wrong index
        self.assertFalse(biased('83 c7 f8 48 89 cf'))  # upper half replaced

    def test_spilled_low_index_requires_exact_movzx_before_sub(self):
        def narrow(copy='0f b6 c8', guard='2c 03 77', store='48 89 4d f8',
                   reload='48 8b 7d f8'):
            return self.starts(switch(prefix=copy+' '+store, guard=guard, between=reload))
        # MOVZX ECX, AL then spill RCX, subtract from AL and reload RDI.
        self.assertEqual(narrow(), {FIRST, SECOND})
        self.assertEqual(narrow('48 0f b6 c8', '2c 04 73'), {FIRST, SECOND})
        self.assertEqual(narrow('0f b7 c8', '66 83 e8 03 77'), {FIRST, SECOND})
        for copy in ('89 c1', '0f be c8', '0f b6 ca', '0f b6 cc', '0f b7 c8',
                     '66 0f b6 c8', '0f b6 c8 90'):
            with self.subTest(copy=copy):
                self.assertFalse(narrow(copy))
        self.assertFalse(narrow(guard='2c 03 7f'))  # signed
        self.assertFalse(narrow(guard='80 ec 03 77'))  # AH
        self.assertFalse(narrow(guard='2c 03 77', store='48 89 55 f8'))
        self.assertFalse(narrow(reload='48 8b 7d f0'))
        self.assertFalse(narrow('0f b6 cd', '40 80 ed 03 77'))  # BPL changes the frame
        self.assertFalse(self.starts(switch(guard='40 80 ff 03 77')))

    def test_large_readonly_switch_and_exact_limit(self):
        def large(count, truncate=False):
            guard = '48 81 ff ' + pack('<I', count-1).hex() + ' 77'
            data = switch(guard=guard, entries=())[:TABLE]
            table = pack('<i', FIRST-TABLE)*(count-1) + pack('<i', SECOND-TABLE)
            return self.starts(data, [(BASE+TABLE, table[:-1] if truncate else table)])
        self.assertEqual(large(257), {FIRST, SECOND})
        self.assertEqual(large(1024), {FIRST, SECOND})
        self.assertFalse(large(1025))
        self.assertFalse(large(1024, True))

    def test_recovered_case_keeps_call_continuation(self):
        data = switch(prefix='89 cf', guard='83 ff 03 77', entries=(FIRST,)*4)
        data[FIRST:FIRST+7] = bytes.fromhex('e8 03 00 00 00 90 c3')
        rows = discover(data, BASE, BASE, providers=(targets,))
        blocks, _, _ = inventory(rows, len(rows))
        self.assertEqual(blocks[BASE+FIRST][-1][2], [BASE+SECOND, BASE+FIRST+5])
        self.assertIn(BASE+FIRST+5, blocks)
        self.assertNotIn(BASE+FIRST+1, blocks)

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
