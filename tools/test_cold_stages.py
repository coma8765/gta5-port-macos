"""Synthetic wall clocks and a generated four-byte static image."""
from contextlib import redirect_stderr
from io import StringIO
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import arm_prebuild
from cold_stages import Clock, STAGES, reconcile


class ColdStages(unittest.TestCase):
    def test_outer_clock_includes_inspection_and_exit(self):
        with patch('cold_stages.time.monotonic_ns', side_effect=range(12, 19)):
            clock = Clock()
            for stage in STAGES[1:]:
                clock.mark(stage)
            events = clock.finish()
        result = reconcile(7, 25, events)
        self.assertEqual(result['stages_ns'], dict(startup=6, discovery=1, planning=1,
                                                   data=1, executable=1, publish=8))
        self.assertEqual((result['gap_ns'], result['overlap_ns']), (12, 0))

    def test_nested_ties_parallel_jobs_and_idle_gaps(self):
        events = [('discovery', 10, 24), ('planning', 20, 36), ('data', 21, 29),
                  ('data', 35, 46), ('executable', 49, 64), ('executable', 53, 58),
                  ('data', 55, 59), ('publish', 70, 80)]
        expected = dict(startup=10, discovery=14, planning=12, data=17, executable=17, publish=20)
        for rows in (events, reversed(events)):
            result = reconcile(0, 90, rows)
            self.assertEqual(result, dict(stages_ns=expected, gap_ns=29, overlap_ns=16))
            self.assertEqual(sum(result['stages_ns'].values()), 90)

    def test_incomplete_or_out_of_window_intervals_fail(self):
        events = [(stage, i, i + 1) for i, stage in enumerate(STAGES)]
        with self.assertRaises(ValueError):
            reconcile(0, 10, events[:-1])
        for stage, start, stop in [('bad', 0, 1), ('startup', -1, 1), ('publish', 8, 11),
                                   ('data', 2, 2), ('discovery', False, 3), ('data', 0, 0.5)]:
            with self.assertRaises(ValueError):
                reconcile(0, 10, [*events, (stage, start, stop)])

    def test_timing_preserves_generated_headers_and_tables(self):
        def generate(timings):
            with TemporaryDirectory() as folder, redirect_stderr(StringIO()):
                root = Path(folder)
                for name in ('callbacks', 'tables'):
                    (root / name).touch()
                image = root / 'image'
                image.write_bytes(bytes.fromhex('90 eb 00 c3'))
                arm_prebuild.generate_images(root / 'program.hpp', image, 4096, 4096,
                                             False, (), timings, [])
                return {p.name: p.read_bytes() for p in root.iterdir()}

        control = generate({})
        clock = Clock()
        timings = dict(_clock=clock)
        self.assertEqual(generate(timings), control)
        self.assertIn('resumes.hpp', control)
        self.assertIn('sites.bin', control)
        self.assertIn('discovery_ms', timings)
        self.assertEqual({s for s, _, _ in clock.finish()}, set(STAGES[:-1]))


if __name__ == '__main__':
    unittest.main()
