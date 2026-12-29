import unittest

from arm_cold_report import split_spans, summary


class ColdReport(unittest.TestCase):
    def test_overlap_endpoints_and_drain(self):
        self.assertEqual(list(split_spans([(8, 12), (2, 9), (14, 20)], [1, 5, 10, 15, 21])), [3, 5, 3, 5])
        with self.assertRaises(ValueError):
            list(split_spans([(3, 11)], [1, 10]))

    def test_first_touch(self):
        rows = [
            'ARM_COLD_SESSION 1 8 21 0',
            'ARM_COLD_SPAN image 2 2',
            'ARM_COLD_SPAN codegen 3 6',
            'ARM_COLD_SPAN publish 6 7',
            'ARM_COLD_GAP 42 opcode 1 3',
            'ARM_COLD frame=1 charges=4 checked=3',
            'FEX_FRAME 1 5',
            'ARM_CHECKED_CHARGES 1 1',
            'ARM_COLD_LINKS frame=1 invocations=9',
            'ARM_CHECKED_SITE 42 3 1 400',
            'FEX_COMPILE 1 1 7 16 1',
            'RT_FRAME {"retire_ns":18}',
        ]
        result = summary(rows)
        self.assertEqual(result['startup']['outside_cold_pct'], 20)
        self.assertEqual(result['startup']['checked_calls'], 3)
        self.assertEqual(result['startup']['worst_call_pct'], 25)
        self.assertEqual(result['startup']['fex_retired'], 1)
        self.assertEqual(result['checked_by_ns'], [('opcode', 400)])
        self.assertEqual(result['native_to_first_flip_ms'], 4e-6)
        self.assertTrue(result['compiled_before_guest'])
        self.assertFalse(summary(rows[:-1])['complete'])
        with self.assertRaises(ValueError):
            summary(rows+rows[-1:])
        dropped = summary(['ARM_COLD_SESSION 1 8 21 1']+rows[1:])
        self.assertFalse(dropped['trace_complete'])
        self.assertIsNone(dropped['native_to_first_flip_ms'])
        self.assertEqual(dropped['startup']['checked_calls'], 3)


if __name__ == '__main__':
    unittest.main()
