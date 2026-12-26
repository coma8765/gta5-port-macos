"""Estimate CPU-weighted memory check shares within reviewed native code.

    python3 -IB tools/arm_pc_active.py arm-pc.tsv classes.tsv

See experiments/live/arm_pc_sample.md for the private class map and limits.
No guest address, executable offset or absolute timestamp is printed.
"""
import argparse
from bisect import bisect_right
import json
from pathlib import Path
import re


def require(ok):
    if not ok:
        raise ValueError('invalid active PC capture or classification')


def number(field):
    require(re.fullmatch(r'[0-9]{1,20}', field))
    value = int(field)
    require(value < 1 << 64)
    return value


def analyze(capture, classes):
    lines = iter(capture)

    def row(kind):
        fields = next(lines, '').split()
        require(fields and fields[0] == kind)
        return fields[1:]

    version, uuid, first, last, seed = row('ARM_PC_SAMPLE')
    require(version == '2' and re.fullmatch('[0-9a-f]{32}', uuid))
    first, last, seed = map(number, (first, last, seed))
    require(2 <= first <= last < 1 << 32 and last-first < 600 and 0 < seed < 1 << 32)
    count, outside, dropped, errors = map(number, row('COUNTS'))
    require(0 < count <= 262144 and outside <= count and not dropped and not errors)

    ranges = iter(classes)
    require(next(ranges, '').split() == ['ARM_PC_CLASSES', uuid])
    starts, ends, labels = [], [], []
    for line in ranges:
        start, end, label = line.split()
        a, b = number(start), number(end)
        require(a < b and a % 4 == b % 4 == 0 and (not ends or ends[-1] <= a))
        require(label in ('check', 'mixed', 'work', 'excluded'))
        starts.append(a)
        ends.append(b)
        labels.append(label)
    require(starts)

    boundaries, samples = {}, {f: [] for f in range(first, last+1)}
    for i in range(first-1, last+1):
        n, t, cpu = map(number, row('B'))
        require(n == i and t and cpu)
        if i >= first:
            prior, prev_cpu = boundaries[i-1]
            require(t > prior and 0 <= cpu-prev_cpu <= t-prior+50000)
        boundaries[i] = t, cpu

    prev_end = prev_after = 0
    missing = 0
    for _ in range(count):
        n, t, pc, end, before, after, running = row('S')
        n, t, end, before, after, running = map(number, (n, t, end, before, after, running))
        require(n in samples and boundaries[n-1][0] <= t < boundaries[n][0])
        require(prev_end <= t <= end and before <= after and prev_after <= after and running <= 1)
        prev_end, prev_after = end, after
        label = 'unknown'
        if pc == '-':
            missing += 1
        else:
            offset = number(pc)
            index = bisect_right(starts, offset) - 1
            if index >= 0 and offset < ends[index]:
                label = labels[index]
        samples[n].append((t, end, after, running, label))
    require(missing == outside and not any(lines))

    rows = []
    for i, points in samples.items():
        _, start = boundaries[i-1]
        wall_end, stop = boundaries[i]
        cpu = stop-start
        weighted = dict(check=0, mixed=0, work=0, excluded=0, unknown=0)
        eligible = 0
        previous = None
        for t, end, after, running, label in points:
            if end >= wall_end:
                continue
            # Mach exposes microseconds for each of user and system time.
            # The pre-PC reading may lag until thread_get_state refreshes it.
            valid = running and end-t <= 50000 and start-2000 <= after <= stop+2000
            sample = min(stop, max(start, after))
            if previous and valid:
                prior_wall, prior_cpu, prior_label = previous
                elapsed, delta = end-prior_wall, sample-prior_cpu
                if 0 < elapsed <= 500000 and elapsed*4 <= delta*5 and delta <= elapsed+10000:
                    # Midpoint interpolation. Never carry one endpoint across
                    # a blocked interval, a long sampling gap or a frame edge.
                    weighted[prior_label] += delta//2
                    weighted[label] += delta-delta//2
                    eligible += 1
            previous = (end, sample, label) if valid else None
        gap = cpu-sum(weighted.values())
        require(gap >= 0)
        known = weighted['check'] + weighted['work'] + weighted['mixed']
        uncertain = weighted['unknown'] + gap
        candidate = known + uncertain
        rows.append(dict(frame=i, owner_cpu_ns=cpu, samples=len(points), eligible_pairs=eligible,
                         estimated_ns=weighted, gap_ns=gap, classified_native_ns=known,
                         check_pct=100*weighted['check']/known if known else None,
                         with_mixed_pct=100*(known-weighted['work'])/known if known else None,
                         with_unresolved_pct=100*(candidate-weighted['work'])/candidate if known else None))
    return dict(diagnostic_only=True, criterion='unverified', seed=seed, rows=rows)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('classes', type=Path)
    args = parser.parse_args()
    try:
        with args.capture.open() as capture, args.classes.open() as classes:
            print(json.dumps(analyze(capture, classes), indent=2, allow_nan=False))
    except (OSError, ValueError):
        parser.error('invalid active PC capture or classification')
