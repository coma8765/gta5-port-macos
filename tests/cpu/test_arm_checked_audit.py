"""Synthetic owner events, including a productive prefix that refuses inside a block."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_checked_audit import analyze, classifier, ranked


IMAGE = dict(base=100, size=40, sha256='aa'*32, discovered=[100, 102, 104, 106, 108],
             lowered=[100, 102, 104, 106], emitted=[100, 102, 104], public_entries=[100], block_lengths=[[100, 3]])


def counters(seq, entries, calls, charges, retired, probes, scoped=0):
    total = charges + retired
    return [f'ARM_AUDIT F {seq}\n',
            f'ARM_SCOPED_RET {seq} {scoped}\n',
            f'ARM_OWNER {seq} {seq} 0 {probes}\n',
            f'ARM_NATIVE {seq} {entries+probes} {entries} {charges} {entries} 0 0 {retired} 0\n',
            f'FEX_FRAME {seq} {total} {total} {calls}' + ' 0'*25 + '\n']


def events(*rows):
    return [f'ARM_AUDIT {row}\n' for row in rows]


START = counters(1, 1, 0, 1, 0, 0)
TRACE = (START + events('N 100 102 1 refused', 'P 102 missing', 'C 102 102 0 0 10 memory',
                       'C 102 104 1 1 10 retired', 'P 104 missing', 'C 104 100 1 0 10 retired',
                       'N 100 100 2 dynamic') + counters(2, 3, 3, 4, 2, 2))


def rankings(seq, sites):
    work = sorted(sites, key=lambda s: (-s[2], -s[1], s[0]))[:12]
    calls = sorted(sites, key=lambda s: (-s[1], s[0]))[:32]
    return ([f'ARM_RESIDUAL {seq} {pc} {n} {r} {int(pc == 100)}\n' for pc, n, r, _ in work] +
            [f'ARM_CALLSITE {seq} {pc} {n} {e} {r} {int(pc == 100)}\n' for pc, n, r, e in calls])


class RankedAudit(unittest.TestCase):
    def test_first_and_subwindow(self):
        sites = [(100, 4, 3, 1), (102, 2, 1, 1), (108, 2, 2, 0),
                 (99999991, 1, 0, 1), (0, 3, 2, 1)]
        log = (rankings(1, sites) + counters(1, 2, 12, 8, 8, 9) +
               rankings(2, [(100, 3, 0, 3)]) + counters(2, 3, 15, 10, 8, 11) +
               counters(3, 4, 15, 11, 8, 11))
        first = ranked(iter(['ARM_NATIVE_THREADS count=3\n'] + log), IMAGE, 1, 1)
        self.assertEqual(first['totals'], dict(entries=2, charges=8, requests=9, calls=12,
                                               retired=8, empty_min=4, empty_max=4))
        self.assertEqual({k: v['calls'] for k, v in first['locations'].items()},
                         dict(public=4, interior=2, unsupported=2, outside=1, unknown=3))
        self.assertEqual(first['residuals'], [dict(frame=1, calls=0, retired=0, pooled_calls=3, pooled_retired=2)])
        self.assertNotIn('99999991', str(first))
        tail = ranked(log, IMAGE, 2, 3)
        self.assertEqual(tail['totals'], dict(entries=2, charges=3, requests=2, calls=3,
                                              retired=0, empty_min=3, empty_max=3))
        self.assertEqual([r['frame'] for r in tail['residuals']], [2, 3])

    def test_capped_union_and_unseen_tail(self):
        # The only productive site does not rank by calls.
        sites = [(500+i, 2, 0, 2) for i in range(32)] + [(108, 1, 1, 0)]
        log = rankings(1, sites) + counters(1, 1, 68, 1, 1, 38)
        result = ranked(log, IMAGE, 1, 1)
        self.assertEqual(result['locations']['unsupported']['retired'], 1)
        self.assertEqual(result['locations']['unknown'], dict(calls=3, retired=0, empty_min=3, empty_max=3))
        self.assertEqual(result['residuals'][0]['calls'], 3)
        self.assertEqual(result['totals']['empty_min'], 67)
        # No hidden site could retire here because the twelfth row has none.
        with self.assertRaises(ValueError):
            ranked(rankings(1, sites) + counters(1, 1, 68, 1, 2, 38), IMAGE, 1, 1)

    def test_adapter_bounds(self):
        sites = [(500+i, 3, 4, 2) for i in range(32)] + [(108, 2, 9, 1)]
        rows = counters(1, 1, 99, 1, 140, 0)
        rows[2] = 'ARM_OWNER 1 0 1 0\n'
        result = ranked(rankings(1, sites) + rows, IMAGE, 1, 1)
        self.assertEqual(result['locations']['unsupported'], dict(calls=2, retired=9, empty_min=0, empty_max=1))
        self.assertEqual(result['totals']['empty_min'], 64)
        self.assertEqual(result['totals']['empty_max'], 65)

    def test_inconsistent_rankings(self):
        sites = rankings(1, [(100, 2, 1, 1)])
        rows = counters(1, 1, 2, 1, 1, 1)
        log = sites + rows
        for broken in (sites[:1] + log, sites[1:] + rows, log[:-1], log + rows,
                       [sites[0].rstrip()] + log[1:], [sites[0]] + ['ARM_CALLSITE 1 100 2 0 1 1\n'] + rows,
                       ['ARM_RESIDUAL 1 100 1 1 1\n'] + log[1:], ['ARM_RESIDUAL 1 100 2 1 0\n'] + log[1:],
                       sites + counters(1, 1, 3, 1, 1, 2), sites + counters(1, 1, 1, 1, 1, 1),
                       sites + counters(1, 1, 2, 1, 1, 0), rows, log + sites):
            with self.assertRaises(ValueError):
                ranked(broken, IMAGE, 1, 1)
        with self.assertRaises(ValueError):
            ranked(log, IMAGE, 1, 2)


class CheckedAudit(unittest.TestCase):
    def test_retry_and_reentry(self):
        result = analyze(TRACE, IMAGE, 2, 2)
        self.assertEqual(result['steps'], dict(initial=1, retry=1, following=1))
        self.assertEqual(result['ends'], dict(reentry=1))
        self.assertEqual(result['origins'], {'refused/interior/missing/refused':
                         dict(runs=1, productive_runs=1, calls=3, retired=2, empty=1, retries=1)})

    def test_service_and_empty_native(self):
        log = START + events('S service', 'P 500 missing', 'C 500 500 0 0 10 memory',
                             'S scoped', 'N 100 100 0 refused', 'P 100 ordinary',
                             'C 100 102 1 0 10 retired') + counters(2, 1, 2, 1, 1, 2, 1)
        result = analyze(log, IMAGE, 2, 2)
        self.assertEqual(result['ends'], dict(service=1, window_end=1))
        self.assertEqual(result['origins']['service/outside/missing/external']['empty'], 1)
        self.assertEqual(result['origins']['scoped/public/ordinary/refused']['retired'], 1)

    def test_short_target_after_prefix(self):
        log = START + events('N 100 100 3 boundary', 'N 100 100 0 boundary',
                             'P 100 ordinary', 'C 100 102 1 0 2 retired',
                             'P 102 missing', 'C 102 104 1 0 1 retired',
                             'P 104 missing', 'C 104 100 1 0 4096 retired',
                             'N 100 100 3 boundary') + counters(2, 3, 3, 7, 3, 3)
        result = analyze(log, IMAGE, 2, 2)
        self.assertEqual(result['short_budget'], dict(after_prefix=1, calls=3, retired=3,
                                                      missing_probes=2, interior_calls=2, after_renewal=1))
        with self.assertRaises(ValueError):
            analyze(log[:6]+log[7:], IMAGE, 2, 2)

    def test_equal_budget_and_indirect_miss(self):
        log = START + events('N 100 100 0 refused', 'P 100 ordinary',
                             'C 100 100 1 0 3 retired', 'N 100 110 3 dynamic',
                             'P 110 missing', 'C 110 100 1 0 2 retired') + counters(2, 2, 2, 4, 2, 2)
        result = analyze(log, IMAGE, 2, 2)
        self.assertFalse(result['short_budget'])
        self.assertEqual(set(result['origins']), {'refused/public/ordinary/refused',
                                                  'missing/undiscovered/missing/dynamic'})

    def test_inventory(self):
        label = classifier(IMAGE)
        self.assertEqual(list(map(label, [0, 50, 100, 102, 106, 108, 110])),
                         ['unknown', 'outside', 'public', 'interior', 'unemitted',
                          'unsupported', 'undiscovered'])

    def test_post_snapshot_drain(self):
        drain = events('S service', 'P 500 missing', 'C 500 500 0 0 8 memory', 'C 500 500 0 1 8 guard')
        shutdown = ['FEX_STATS {"native_calls":5,"native_instructions":6}\n']
        result = analyze(TRACE+drain+shutdown, IMAGE, 2, 2)
        self.assertEqual(result['drain_calls'], 2)
        self.assertEqual(result['totals']['calls'], 3)
        for tail in (drain, drain[:-1]+shutdown, drain[1:]+shutdown, shutdown,
                     drain[:2]+events('C')+shutdown, drain[:2]+events('X')+shutdown,
                     drain+events('X')+shutdown, drain+shutdown+events('S service'),
                     drain[:-1]+events('C 500 500 0 1 9 guard')+shutdown):
            with self.assertRaises(ValueError):
                analyze(TRACE+tail, IMAGE, 2, 2)

    def test_truncated_and_unbalanced(self):
        for log in (TRACE[:-1], TRACE[:-4], TRACE[:6]+TRACE[7:], TRACE+events('S service'),
                    TRACE[:5]+TRACE[6:], TRACE+events('F 3'),
                    TRACE[:-1]+[TRACE[-1].rstrip()], TRACE[:5]+events('C 100 100 0 1 1 guard')+TRACE[5:]):
            with self.assertRaises(ValueError):
                analyze(log, IMAGE, 2, 2)


if __name__ == '__main__':
    unittest.main()
