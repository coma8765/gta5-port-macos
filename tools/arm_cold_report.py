"""Aggregate private first-touch diagnostics without printing guest addresses."""
import argparse
from collections import Counter
import json
import statistics
from pathlib import Path

from arm_host_time import require, stats, unique
from arm_checked_forms import checked_forms
from arm_outer_clock import measure
from arm_startup import build_inventory, decode, inventory
from fex_compare import identity


def split_spans(spans, boundaries):
    """Clip the union of blocking intervals to successive retirements."""
    merged = []
    for a, b in sorted(spans):
        require(boundaries[0] <= a <= b <= boundaries[-1], 'span outside session')
        if merged and a <= merged[-1][1]:
            merged[-1][1] = max(merged[-1][1], b)
        else:
            merged.append([a, b])
    index = 0
    for left, right in zip(boundaries, boundaries[1:]):
        require(left < right, 'nonmonotone milestones')
        total = 0
        while index < len(merged):
            a, b = merged[index]
            total += max(0, min(b, right) - max(a, left))
            if b > right:
                break
            index += 1
        yield total


def summary(lines):
    def rows(key):
        return [line.split()[1:] for line in lines if line.startswith(key+' ')]
    times = [decode(line.partition(' ')[2])['retire_ns'] for line in lines if line.startswith('RT_FRAME ')]
    cold = [unique([(k, int(v)) for k, v in (x.split('=') for x in row)]) for row in rows('ARM_COLD')]
    cost, count = Counter(), Counter()
    for _, reason, n, ns in rows('ARM_COLD_GAP'):
        count[reason] += int(n)
        cost[reason] += int(ns)
    result = dict(retired=len(times), cold_returns=len(cold),
                  negative_entries=count.most_common(), negative_compile_ns=cost.most_common())
    if cold:
        result['last_owner'] = cold[-1]
    if rows('ARM_CHECKED_TOTAL') or rows('ARM_CHECKED_FORM'):
        result['checked_forms'] = checked_forms(lines)
    reasons = {pc: why for pc, why, _, _ in rows('ARM_COLD_GAP')}
    calls, durations = Counter(), Counter()
    for pc, n, retired, elapsed in rows('ARM_CHECKED_SITE'):
        reason = reasons.get(pc, 'other')
        calls[reason] += int(n)
        durations[reason] += int(elapsed)
    result.update(checked_by_calls=calls.most_common(), checked_by_ns=durations.most_common())
    if not rows('ARM_COLD_SESSION'):
        return dict(result, complete=False)
    session, = rows('ARM_COLD_SESSION')
    selected, first, drain, dropped = map(int, session)
    spans = [(int(a), int(b), k) for k, a, b in rows('ARM_COLD_SPAN')]
    image, = [a for a, b, k in spans if k == 'image']
    require(0 <= dropped and selected <= image <= first <= drain, 'incomplete startup trace')
    result.update(trace_complete=not dropped, dropped=dropped)
    result.update(image_to_guest_ms=(first-image)/1e6, guest_to_drain_ms=(drain-first)/1e6)
    if not times:
        elapsed, = split_spans([(a, b) for a, b, _ in spans], [selected, drain])
        return dict(result, complete=False, partial_native_compilation_ms=None if dropped else elapsed/1e6)
    require(first <= times[0], 'invalid first retirement')
    blocked = list(split_spans([(a, b) for a, b, _ in spans], [selected, *times, drain]))
    early = {k for a, b, k in spans if image <= a < b <= first}
    sequence = list(range(1, len(times)+1))
    require([r['frame'] for r in cold] == sequence, 'incomplete native returns')
    for key in ('FEX_COMPILE', 'FEX_FRAME'):
        require([int(r[0]) for r in rows(key)] == sequence, 'invalid '+key)
    checked = [int(r[2]) for r in rows('FEX_COMPILE')]
    charges = [int(r[1]) for r in rows('FEX_FRAME')]
    retired = rows('ARM_CHECKED_CHARGES')
    require([int(r[0]) for r in retired] == sequence, 'missing checked retirement evidence')
    delta = [b-a for a, b in zip([0]+checked, checked)]
    require(min(delta) >= 0, 'decreasing checked compile time')
    result.update(complete=True, selection_to_guest_ms=(first-selected)/1e6,
                  selection_to_flip_ms=(times[0]-selected)/1e6,
                  compiled_before_guest=None if dropped else {'codegen', 'publish'} <= early,
                  native_to_first_flip_ms=None if dropped else blocked[0]/1e6,
                  native_largest_later_ms=None if dropped else max(blocked[1:])/1e6,
                  checked_first_return_ms=delta[0]/1e6,
                  checked_largest_later_ms=max(delta[1:], default=0)/1e6)
    links = [unique([(k, int(v)) for k, v in (x.split('=') for x in row)]) for row in rows('ARM_COLD_LINKS')]
    if links:
        require([r['frame'] for r in links] == sequence, 'incomplete link counts')
    fractions = []
    if links:
        previous = previous_calls = 0
        for link, row in zip(links, cold):
            visits, calls = link['invocations'] - previous, row['checked'] - previous_calls
            require(visits >= 0 and calls >= 0 and visits+calls > 0, 'invalid per-frame counts')
            fractions.append(100*calls/(calls+visits))
            previous, previous_calls = link['invocations'], row['checked']
    for name, start, end in [('startup', 1, 1), ('session', 1, len(times)), ('gameplay', 1822, 1940)]:
        if end > len(times):
            continue

        def difference(series):
            return series[end-1] - (series[start-2] if start > 1 else 0)
        total = difference(charges)
        native = difference([r['charges'] for r in cold])
        attempts = difference([r['checked'] for r in cold])
        fex = difference([int(r[1]) for r in retired])
        require(total > 0 and 0 <= native <= total and 0 <= fex <= total-native and attempts >= 0,
                'invalid guest charges')
        result[name] = dict(guest=total, cold_native=native, checked_calls=attempts,
                            fex_retired=fex, fex_pct=100*fex/total, outside_cold_pct=100*(total-native)/total)
        if all(k in cold[0] for k in ('setup_ns', 'compile_ns', 'publish_ns')):
            result[name]['native_setup_emit_publish_ms'] = difference(
                [r['setup_ns']+r['compile_ns']+r['publish_ns'] for r in cold])/1e6
        if links:
            invocations = difference([r['invocations'] for r in links])
            require(invocations >= 0 and invocations+attempts > 0, 'invalid invocation count')
            window = fractions[start-1:end]
            result[name].update(invocations=invocations, checked_call_pct=100*attempts/(invocations+attempts),
                                worst_frame=start+window.index(max(window)), worst_call_pct=max(window),
                                call_violations=sum(x >= 1 for x in window))
    return result


def compare(run, reference, build):
    require(build_inventory(build, 'cold') == decode((run/'build.json').read_text()), 'stale build')
    options = decode((run/'options.json').read_text())
    require(options.get('PS5_EXPERIMENT_ARM_COLD') == '1' and options.get('PS5_ARM_COLD_CASE') == 'cold',
            'wrong rollout or case')
    require(Path(options['PS5_ARM_CACHE_ROOT']).resolve() != Path(options['PS5_ARM_INPUT_ROOT']).resolve(),
            'aliased roots')
    for key in ('PS5_ARM_INPUT_ROOT', 'PS5_ARM_CACHE_ROOT'):
        require(not inventory(Path(options[key])), 'unexpected input')
    lines = (run/'stderr.log').read_text().splitlines()
    result = summary(lines)
    if result['retired'] != 1940 or not result['complete']:
        return dict(result, parity=False)
    candidate, control = identity(run), identity(reference)
    require(candidate[0] == control[0], 'changed inputs')
    require(len(control[2]) == len(candidate[2]) == 1940, 'missing frames')
    mismatch = next((i for i, (a, b) in enumerate(zip(candidate[2], control[2]), 1) if a != b), None)
    result.update(parity=candidate == control, captures=len(candidate[3]), first_frame_difference=mismatch,
                  matching_guest=candidate[1] == control[1], matching_files=candidate[3] == control[3])
    try:
        timing = measure(lines, 1822, 1940, rows=True)
    except ValueError as error:
        return dict(result, timing_verified=False, timing_error=str(error))
    result.update(timing_verified=True, frame_lag=timing['frame_lag'], gameplay_frames=timing['count'],
                  returns_per_second=timing['count']*1e9/sum(r['return_wall_ns'] for r in timing['rows']),
                  wait_host_ms=sum(r['wait_host_ns'] for r in timing['rows'])/1e6)
    for key, limit in [('cpu_upper_ns', 10_000_000), ('host_ns', 16_000_000)]:
        ns = [row[key] for row in timing['rows']]
        result[key.removesuffix("_ns")] = dict(stats(ns), median_ms=statistics.median(ns)/1e6,
                                                violations=sum(x > limit for x in ns))
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('run', 'reference', 'build'):
        parser.add_argument(name, type=Path)
    report = compare(**vars(parser.parse_args()))
    print(json.dumps(report, indent=2))
    raise SystemExit(0 if report['parity'] and report['trace_complete'] and report['timing_verified'] else 1)
