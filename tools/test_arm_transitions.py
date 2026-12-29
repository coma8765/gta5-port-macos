import json
import unittest

from arm_transitions import PHASES, SITES, compare


def session(profile):
    lines = ['CPU_BACKEND native-arm64']
    elapsed = 0
    for i, duration in enumerate((100, 2, 4), 1):
        elapsed += duration * (1_100_000 if profile else 1_000_000)
        lines.append('SCOPED_CPU ' + json.dumps(dict(kind='skipped', services=i,
                                                     engine_ns=elapsed, elapsed_ns=elapsed*2)))
        lines.append(f'ARM_NATIVE {i} {i} {i} {80*i} {i} 1 0 {i} 0')
        lines.append(f'ARM_OWNER {i} {i} 0 {i}')
        fex = [i, 100*i, 99*i, 2*i] + [0]*25
        fex[17:20] = [i*300_001, i*400_000, i]
        lines.append('FEX_FRAME ' + ' '.join(map(str, fex)))
        if profile:
            costs = {('service', 'empty'): 100_000, ('other', 'retry_checked'): 200_000,
                     ('service', 'reference'): 400_000, ('other', 'flags'): i*10_000}
            for site in SITES:
                for phase in PHASES:
                    ns = costs.get((site, phase), 0)
                    lines.append(f'ARM_TRANSITION {i} {site} {phase} {int(bool(ns))} {ns}')
    return '\n'.join(lines + ['SCOPED_CPU {"kind":"summary"}'])


class Transitions(unittest.TestCase):
    def test_pair(self):
        report = compare(session(False), session(True), 3)
        self.assertEqual(report['startup']['engine_ms']['control']['mean'], 100)
        steady = report['steady']
        self.assertEqual(steady['engine_ms']['control']['mean'], 3)
        self.assertAlmostEqual(steady['elapsed_ms']['overhead_pct'], 10)
        self.assertAlmostEqual(steady['engine_ms']['delta']['median'], .3)
        self.assertEqual(steady['ranked_ms'][0]['phase'], 'reference')
        self.assertEqual(steady['ranked_ms'][0]['count'], 2)
        self.assertEqual(steady['ranked_ms'][-1]['p95'], .03)

    def test_reject_inconsistent_pair(self):
        control, profile = session(False), session(True)
        row = 'ARM_TRANSITION 2 service empty 1 100000'
        for bad in ('', row+'\n'+row, row.replace('service', 'unknown'),
                    row.replace('100000', '-1'), row.replace('1 100000', '2 100000'),
                    row.replace('100000', '110000')):
            with self.assertRaises(ValueError):
                compare(control, profile.replace(row, bad), 3)
        with self.assertRaises(ValueError):
            compare(profile, profile, 3)


if __name__ == '__main__':
    unittest.main()
