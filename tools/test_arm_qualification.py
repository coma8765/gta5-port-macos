"""Matched replay directories built entirely from synthetic records."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'tools'), str(ROOT / 'tests/runtime'), str(ROOT / 'tests/cpu')]
from arm_qualification import budget, compare
import arm_runtime_criteria as criteria
from ssh_bench import save
from test_arm_runtime_criteria import log as counters
from test_outer_clock import log, sample, upper_log


def replay(run, diagnostic, static_mode):
    (run / 'samples').mkdir(parents=True)
    (run / 'samples' / 'private.rgba').write_bytes(b'visible')
    (run / 'exit.txt').write_text('0')
    save(run / 'context.json', dict(model='test', power_source='AC Power'))
    monitor = dict(clock='CLOCK_MONOTONIC_RAW', monotonic_ns=1050000, uptime_ns=1050000, contended=False)
    (run / 'load.jsonl').write_text(json.dumps(monitor))
    save(run / 'inputs.json', dict(image='private-image', shaders='index', frame_lag=1,
                                   load=2, skip=0, frames=2))
    options = dict(PS5_FEX_TIMING='1' if diagnostic else '0')
    if not diagnostic:
        options['PS5_EXPERIMENT_ARM_OUTER_UPPER'] = '1'
    if static_mode:
        options['PS5_EXPERIMENT_ARM_STATIC'] = '1'
    save(run / 'options.json', options)
    save(run / 'stdout.log', dict(reason='live_frame_limit', executed=True, callbacks_returned=1,
                                  submissions_returned=3, source_unchanged=True))
    a = sample(lag=1, cross=True)
    b = sample(2, 1, True, a[0])
    c = sample(3, 1, False, b[0])
    for frame, _, _ in (a, b, c):
        frame.update(ticket=1, slot=0, display_ticket=1, render_wait_ticket=1,
                     fast_service_returns=1, nonblack_pixels=1, queue=0,
                     terminal_draws=1, inline_draws=0, zero_draws=0, flip_offset=0)
    data = counters(((100, 1), (198, 1), (300, 0)))
    data.append('ARM_NATIVE_THREADS workers=2 handoffs=5 gpu_owner_runs=1')
    if static_mode:
        data.insert(0, 'ARM_STATIC_OWNER admitted=1')
        # One additional empty attempt at return two, with identical guest work.
        for i, line in enumerate(data):
            if line.startswith(('FEX_FRAME 2 ', 'FEX_FRAME 3 ')):
                fields = line.split()
                fields[4] = '3'
                data[i] = ' '.join(fields)
    if diagnostic:
        data.extend(['ARM_OWNER 1 1 0 1', 'ARM_OWNER 2 2 0 2', 'ARM_OWNER 3 3 0 2'])
        for seq, hits in enumerate((100, 198, 300), 1):
            retry = int(seq == 2 and static_mode)
            calls = int(seq < 3) + retry
            events = 'O' + 'A'*hits + ('F' if calls else '') + 'E'*retry
            data.append(f'ARM_DISPATCH {seq} 0 0 0 0 0 {hits} {calls} {retry} {retry} 0')
            data.append(f'ARM_DISPATCH_TRACE {seq} {events}')
    clocks = log if diagnostic else upper_log
    (run / 'stderr.log').write_text('\n'.join(data) + '\n' + ''.join(clocks(a, b, c)))


class Qualification(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.runs = [Path(work.name) / name for name in ('trained', 'static', 'trained-diag', 'static-diag')]
        for i, run in enumerate(self.runs):
            replay(run, diagnostic=i >= 2, static_mode=i % 2)

    def test_window_and_drain(self):
        result = compare(*self.runs)
        self.assertEqual(result['trained']['window']['fex_calls'], 1)
        report = result['static']
        self.assertEqual(report['fast_service_returns'], 2)
        window = report['window']
        self.assertEqual(window['fex_pct'], .4)
        self.assertEqual(window['frames_at_or_above_1pct'], 1)
        self.assertEqual(window['worst_frame'], 2)
        self.assertAlmostEqual(window['fex_instruction_pct'], 100 / 499)
        for key in ('cpu_upper', 'adjusted_host'):
            self.assertEqual(report[key]['samples'], 2)
            self.assertEqual(report[key]['violations'], 0)
        host = report['adjusted_host']
        self.assertEqual(host['median_ms'], .11375)
        self.assertEqual(host['mean_ms'], .11375)
        self.assertEqual(host['p95_ms'], .14)
        self.assertEqual(host['max_ms'], .14)
        for private in ('private-image', 'private.rgba', '0xfeedface', str(self.runs[1])):
            self.assertNotIn(private, json.dumps(result))

    def test_bounds(self):
        with self.assertRaises(ValueError):
            compare(*self.runs, window=(1822, 1940))
        with self.assertRaises(ValueError):
            compare(*self.runs[:3], self.runs[2])
        for limit in (10_000_000, 16_000_000):
            rows = [dict(ns=limit + 1), dict(ns=limit), dict(ns=limit + 1)]
            self.assertEqual(budget(rows, 2, 'ns', limit)['violations'], 1)

    def test_static_pair_transfers(self):
        baseline, candidate, base_diag, trial_diag = self.runs
        for dst, src in ((baseline, candidate), (base_diag, trial_diag)):
            for filename in ('options.json', 'stderr.log'):
                (dst / filename).write_bytes((src / filename).read_bytes())
        with self.assertRaisesRegex(ValueError, 'missing static transfer'):
            compare(*self.runs, static_pair=True)
        for run in (base_diag, trial_diag):
            path = run / 'stderr.log'
            data = path.read_text().replace('ARM_DISPATCH 2 0 0 ', 'ARM_DISPATCH 2 5 4 ')
            path.write_text(data + '\nARM_TRANSFERS 1 0 0 0 50 0 0 0 0 0\n'
                            'ARM_TRANSFERS 2 3 2 3 1 2 1 1 7 12\n'
                            'ARM_TRANSFERS 3 0 0 0 1 0 0 0 0 2\n')
        result = compare(*self.runs, static_pair=True)
        for key in ('baseline', 'candidate'):
            report = result[key]['transfers']
            self.assertEqual(report['leaving'], 5)
            self.assertAlmostEqual(report['leaving_per_million'], 5e6 / 499)
            self.assertEqual(report['graph_local_pct'], 30)
            self.assertEqual(report['resume_steps'], 14)
        for old, new in [('2 3 2 3', '2 3 1 3'), ('2 3 2 3', '2 3 2 5'),
                         ('ARM_TRANSFERS 3', 'ARM_TRANSFERS 2'), ('ARM_TRANSFERS 1', 'missing')]:
            path.write_text(path.read_text().replace(old, new))
            with self.subTest(change=new), self.assertRaises(ValueError):
                compare(*self.runs, static_pair=True)
            path.write_bytes((base_diag / 'stderr.log').read_bytes())

    def test_mismatched_replays(self):
        for name, change in [('inputs.json', dict(image='different')),
                             ('options.json', dict(PS5_FEX_TIMING='1')),
                             ('load.jsonl', dict(contended=True)),
                             ('context.json', dict(model='other')),
                             ('stdout.log', dict(callbacks_returned=0))]:
            path = self.runs[1] / name
            original = path.read_text()
            path.write_text(json.dumps(dict(json.loads(original), **change)))
            with self.subTest(name=name), self.assertRaises(ValueError):
                compare(*self.runs)
            path.write_text(original)
        (self.runs[3] / 'samples' / 'private.rgba').write_bytes(b'changed')
        with self.assertRaises(ValueError):
            compare(*self.runs)

    def test_matching_but_invalid_runs(self):
        for name, change in [('inputs.json', dict(frame_lag=0)), ('inputs.json', dict(frames=0)),
                             ('stdout.log', dict(reason='skip_draw_complete'))]:
            for run in self.runs:
                path = run / name
                original = path.read_text()
                path.write_text(json.dumps(dict(json.loads(original), **change)))
            with self.subTest(change=change), self.assertRaises(ValueError):
                compare(*self.runs)
            for run in self.runs:
                (run / name).write_text(original)
        for run in self.runs:
            path = run / 'stderr.log'
            path.write_text(path.read_text().replace('"nonblack_pixels": 1', '"nonblack_pixels": 0'))
        with self.assertRaises(ValueError):
            compare(*self.runs)

    def test_timing_route_must_match_diagnostic(self):
        path = self.runs[1] / 'stderr.log'
        lines = path.read_text().splitlines()
        for i, line in enumerate(lines):
            if line.startswith('FEX_FRAME 3 '):
                fields = line.split()
                fields[4] = str(int(fields[4]) + 1)
                lines[i] = ' '.join(fields)
        path.write_text('\n'.join(lines))
        with self.assertRaisesRegex(ValueError, 'instrumentation changed'):
            compare(*self.runs)

    def test_worker_and_service_parity(self):
        path = self.runs[3] / 'stderr.log'
        original = path.read_text()
        changed = []
        for line in original.splitlines():
            if line.startswith('FEX_FRAME 3 '):
                fields = line.split()
                fields[23] = '1'
                line = ' '.join(fields)
            changed.append(line)
        for text in (original.replace('workers=2', 'workers=1'), '\n'.join(changed)):
            path.write_text(text)
            with self.assertRaisesRegex(ValueError, 'guest work'):
                compare(*self.runs)

    def test_overflow_only_before_gameplay(self):
        path = self.runs[3] / 'stderr.log'
        lines = path.read_text().splitlines()
        for seq in (1, 2):
            prefix = f'ARM_DISPATCH_TRACE {seq} '
            data = [prefix + '?' + 'A' * ((1 << 22) - 1) if s.startswith(prefix) else s for s in lines]
            path.write_text('\n'.join(data))
            with self.assertRaises(criteria.Invalid):
                criteria.parse(data, 3, require_dispatch=True)
            if seq == 1:
                report = compare(*self.runs)
                self.assertEqual(report['static']['dispatch']['counter_only_frames'], [1])
            else:
                with self.assertRaises(ValueError):
                    compare(*self.runs)

    def test_missing_evidence(self):
        for run, prefix in [(self.runs[0], 'ARM_NATIVE_THREADS '),
                            (self.runs[2], 'ARM_DISPATCH_TRACE '),
                            (self.runs[3], 'ARM_OWNER '), (self.runs[0], 'ARM_GPU_SPANS '),
                            (self.runs[1], 'ARM_STATIC_OWNER '), (self.runs[3], 'ARM_STATIC_OWNER ')]:
            path = run / 'stderr.log'
            original = path.read_text()
            path.write_text(''.join(s for s in original.splitlines(True) if not s.startswith(prefix)))
            with self.subTest(prefix=prefix), self.assertRaises(ValueError):
                compare(*self.runs)
            path.write_text(original)


if __name__ == '__main__':
    unittest.main()
