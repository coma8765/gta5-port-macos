"""Held-out guest call audit and public static entry tests."""
from importlib.util import find_spec
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
if __name__ == '__main__' and not (find_spec('numpy') and find_spec('capstone')):
    sys.exit(77)
import arm_native
from arm_call_coverage import FRAME, INDIRECT, REFERENCE, observations, coverage, complete_trace


class CallTest(unittest.TestCase):
    def test_emitter(self):
        # Direct CALL, indirect CALL, indirect JMP, RET.
        code = bytes.fromhex('e800000000ffd0ffe0c3')
        rows = [dict(pc=4096, hex=code.hex(), retired=1, id=0, insns=4)]
        for enabled in (False, True):
            lines = arm_native.emit(*arm_native.inventory(rows, 1), arm_runtime=True,
                                    image=(4096, code), call_events=enabled)
            events = [line.strip() for line in lines if 'call_audit::' in line]
            self.assertEqual(events, ['call_audit::entered(0x1005ULL, false);',
                                      'call_audit::entered(target, true);'] if enabled else [])

    def setUp(self):
        self.rows = dict(FEX_FRAME=[[0]*33, [0]*33], ARM_NATIVE=[[0]*9, [0]*9])
        self.rx = bytes.fromhex('e800000000eb00c3')

    def read(self, words):
        return observations(words, self.rows, 100, self.rx, 2, 2)

    def test_overflow(self):
        complete = 'ARM_PRIVATE_TRACE status=complete'
        overflow = 'ARM_PRIVATE_TRACE status=overflow'
        complete_trace([complete]*60)
        for lines in ([], [complete]*59, [overflow] + [complete]*59, [complete]*61):
            with self.assertRaises(ValueError):
                complete_trace(lines)

    def test_counts(self):
        current = self.rows['FEX_FRAME'][1]
        current[1] = current[19] = 3
        counts, kinds = self.read([FRAME | 1, 105, INDIRECT | 105, REFERENCE | 1, 100, 105, 0xe8,
                                   REFERENCE | 1, 105, 107, 0xeb, REFERENCE | 1, 107, 100, 0xc3, FRAME | 2])
        self.assertEqual(counts, {105: 3})
        self.assertEqual(kinds, dict(direct=1, indirect=1, reference=1))

    def test_reject_incomplete(self):
        for body in ([], [REFERENCE], [REFERENCE | 2], [REFERENCE | 1, 100, 106, 0xe8],
                     [REFERENCE | 1, (1 << 64)-1, 0, 0], [FRAME | 3]):
            with self.assertRaises(ValueError):
                self.read([FRAME | 1, *body, FRAME | 2])
        with self.assertRaises(ValueError):
            self.read([FRAME | 1, 105])
        for key, index in [('ARM_NATIVE', 7), ('FEX_FRAME', 19), ('FEX_FRAME', 1)]:
            self.rows[key][1][index] = 1
            with self.assertRaises(ValueError):
                self.read([FRAME | 1, 105, FRAME | 2])
            self.rows[key][1][index] = 0

    def test_interiors_and_unknowns(self):
        inventory = dict(base=100, size=8, discovered=[100, 105], lowered=[100, 105],
                         emitted=[100, 105], public_entries=[100])
        stats = coverage({100: 6, 105: 3, 107: 1, 108: 2}, inventory)
        self.assertEqual(stats['excluded_weight'], 2)
        self.assertEqual(stats['stages']['public_entry']['percent'], 60)
        self.assertEqual(stats['missing'], dict(unknown=6, public_entry=3, discovered=1))


if __name__ == '__main__':
    unittest.main()
