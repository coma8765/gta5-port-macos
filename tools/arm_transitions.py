"""Compare disabled and profiled native skip-draw stderr logs, in that order.

Reports milliseconds per interval. Flip 1 covers startup. The remaining
intervals are paired by ordinal, with no claim of identical guest execution.
"""
import argparse
import json
import math
from pathlib import Path
import statistics

from arm_runtime_criteria import require, uint
from skip_draw import intervals, require_native

SITES = ('service', 'other')
ATTEMPTS = ('checked', 'empty', 'retry_checked', 'retry_empty')
PHASES = ATTEMPTS + ('flags', 'vector', 'registers', 'mixed', 'controls', 'reference', 'reentry', 'miss')


def timings(log, flips):
    require_native(log, flips)
    rows = intervals(log, flips)
    first = next(s for s in (json.loads(line.split(' ', 1)[1]) for line in log.splitlines()
                             if line.startswith('SCOPED_CPU ')) if s['kind'] == 'skipped')
    require(0 < first['engine_ns'] <= first['elapsed_ns'], 'invalid startup time')
    return [(1, first['engine_ns']/1e6, first['elapsed_ns']/1e6), *rows]


def transitions(log, flips):
    frames = [{} for _ in range(flips)]
    counters = []
    for line in log.splitlines():
        if line.startswith('ARM_TRANSITION'):
            tag, frame, site, phase, count, ns = line.split()
            seq, count, ns = map(uint, (frame, count, ns))
            require(tag == 'ARM_TRANSITION' and 1 <= seq <= flips and site in SITES and phase in PHASES
                    and (site, phase) not in frames[seq-1] and (count or not ns), 'invalid transition')
            frames[seq-1][site, phase] = count, ns
        elif line.startswith('FEX_FRAME '):
            counters.append(tuple(map(uint, line.split()[1:])))

    calls = checked_ns = references = reference_ns = 0
    for seq, (frame, fex) in enumerate(zip(frames, counters, strict=True), 1):
        require(len(frame) == len(SITES)*len(PHASES) and fex[0] == seq, 'missing transition data')
        for (site, phase), (count, ns) in frame.items():
            if phase in ATTEMPTS:
                calls += count
                checked_ns += ns
            elif phase == 'reference':
                references += count
                reference_ns += ns
        # Each checked bucket rounds its tick conversion down independently.
        require((calls, references, reference_ns) == (fex[3], fex[19], fex[18])
                and 0 <= fex[17] - checked_ns <= len(SITES)*len(ATTEMPTS),
                f'transition accounting mismatch at flip {seq}')
        checked_ns = fex[17]
    return frames


def distribution(values):
    data = sorted(values)
    return dict(mean=statistics.mean(data), median=statistics.median(data),
                p95=data[math.ceil(.95*len(data))-1], max=data[-1])


def window(control, profile, frames):
    result = dict(intervals=len(frames))
    for i, label in enumerate(('engine_ms', 'elapsed_ms'), 1):
        a, b = [row[i] for row in control], [row[i] for row in profile]
        result[label] = dict(control=distribution(a), profile=distribution(b),
                             delta=distribution(y-x for x, y in zip(a, b)),
                             overhead_pct=100*(sum(b)/sum(a)-1))
    costs = []
    for phase in PHASES:
        for site in SITES:
            counts, ns = zip(*(frame[site, phase] for frame in frames))
            if sum(counts):
                costs.append(dict(site=site, phase=phase, count=sum(counts),
                                  **distribution(n/1e6 for n in ns)))
    result['ranked_ms'] = sorted(costs, key=lambda row: -row['mean'])
    return result


def compare(control, profile, flips):
    require(not any(line.startswith('ARM_TRANSITION') for line in control.splitlines()),
            'control contains transition probes')
    a, b = timings(control, flips), timings(profile, flips)
    frames = transitions(profile, flips)
    return dict(startup=window(a[:1], b[:1], frames[:1]),
                steady=window(a[1:], b[1:], frames[1:]))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('control', type=Path)
    parser.add_argument('profile', type=Path)
    parser.add_argument('--flips', type=int, default=181)
    args = parser.parse_args()
    try:
        report = compare(args.control.read_text(), args.profile.read_text(), args.flips)
        print(json.dumps(report, indent=2, allow_nan=False))
    except (OSError, ValueError, KeyError, TypeError, OverflowError):
        parser.error('invalid or incomplete skip-draw pair')
