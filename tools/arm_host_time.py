"""Measure a drained live Metal session using RT_FRAME and ARM_GPU_SPANS pairs."""
import argparse
import json
from pathlib import Path


def require(ok, message):
    if not ok:
        raise ValueError(message)


def unique(items):
    obj = dict(items)
    require(len(obj) == len(items), 'duplicate field')
    return obj


def numbers(obj, *keys):
    values = [obj.get(k) for k in keys]
    require(all(type(v) is int and 0 <= v < 1 << 62 for v in values), 'missing or invalid counter')
    return values


def pairs(lines):
    frame = None
    for line in lines:
        if not line.lstrip().startswith(('RT_FRAME', 'ARM_GPU_SPANS')):
            continue
        tag, sep, payload = line.partition(' ')
        require(sep and tag == ('RT_FRAME' if frame is None else 'ARM_GPU_SPANS'),
                'missing or unexpected marker')
        doc = json.loads(payload, object_pairs_hook=unique, parse_constant=reject_constant)
        require(type(doc) is dict, 'expected an object')
        if frame is None:
            frame = doc
        else:
            yield frame, doc
            frame = None
    require(frame is None, 'missing final GPU record')


def reject_constant(_):
    raise ValueError('invalid JSON constant')


def union_ns(spans, lo, hi):
    total = 0
    for a, b in sorted(spans):
        total += max(0, min(b, hi) - max(a, lo))
        lo = max(lo, b)
    return total


def credit(f, z):
    """Independently recompute the guaranteed GPU-only part of the blocked wait."""
    submit, c, done, join, retire = numbers(f, 'submit_ns', 'gpu_commit_ns', 'gpu_complete_ns',
                                          'join_ns', 'retire_ns')
    seq, j, d, start, end, wait, u, claimed = numbers(
        z, 'sequence', 'join_ns', 'gpu_complete_ns', 'last_commit_start_ns',
        'last_commit_end_ns', 'wait_begin_ns', 'uncertainty_ns', 'excluded_ns')
    require(z.get('valid') is True and (seq, j, d) == (f['sequence'], join, done),
            'invalid or stale GPU record')
    require(submit <= c <= start <= end == wait <= done <= retire and c < done,
            'commit or wait outside frame')
    # The two calibration brackets fit between submission and first commit,
    # and GPU wait completion and retirement. HostTiming adds 2048 ns on each side.
    require(0 < u <= 2048 + (min(c - submit, retire - done) + 1) // 2, 'invalid uncertainty')
    prefix, waited, busy = numbers(f, 'prefix_encode_us', 'wait_us', 'gpu_us')
    require(0 <= start - c - prefix * 1000 <= 1000 and 0 <= done - start - waited * 1000 <= 1000,
            'inconsistent host timers')
    head = numbers(z, 'head_start_ns', 'head_end_ns')
    tail = numbers(z, 'tail_start_ns', 'tail_end_ns')
    split = f.get('gpu_split')
    require(type(split) is bool and (split or (head == [0, 0] and c == start)), 'invalid prefix')
    spans = [head, tail] if split else [tail]
    for (a, b), begin in zip(spans, [c, start] if split else [start]):
        require(0 < a < b and a + u >= begin and b - u <= done, 'device clock outside submission')
    # Integer microseconds truncate. Nanosecond rounding affects at most four endpoints.
    require(-5 <= union_ns(spans, 0, 1 << 62) - busy * 1000 <= 1005, 'inconsistent GPU duration')
    safe = union_ns([(a + u, b - u) for a, b in spans], max(join, wait), done)
    require(safe == claimed, 'incorrect exclusion')
    return safe


def stats(values):
    xs = sorted(values)
    return dict(mean_ms=sum(xs) / len(xs) / 1e6, p95_ms=xs[(95 * len(xs) - 1) // 100] / 1e6,
                max_ms=xs[-1] / 1e6)


def measure(lines, first, last, rows=False, *, upper_only=False):
    require(1 <= first <= last, 'invalid measurement range')
    lag = previous_ret = previous_end = None
    pending = count = deferred = 0
    samples = []
    for count, (f, z) in enumerate(pairs(lines), 1):
        seq, mode, r, s, t, j, e = numbers(f, 'sequence', 'frame_lag', 'resume_ns',
                                          'submit_ns', 'guest_ret_ns', 'join_ns', 'retire_ns')
        if upper_only:
            require(f.get('cpu_timing') == 'upper_only' and 'unicorn_us' not in f,
                    'expected upper-only CPU timing')
        else:
            require('cpu_timing' not in f, 'unexpected CPU timing mode')
            cpu, = numbers(f, 'unicorn_us')
            require(cpu * 1000 <= s - r, 'engine duration exceeds submission interval')
        require(seq == count <= last and mode in (0, 1), 'wrong sequence or lag')
        if count == 1:
            lag, previous_ret, previous_end = mode, r, r
        require(mode == lag and f.get('origin') == 'live' and f.get('clock') == 'monotonic' and
                f.get('backend') == 'metal' and f.get('status') == 'gpu_completed' and
                f.get('output_reused') is False, 'unsupported frame')
        cross = f.get('cross_frame')
        require(0 < r == previous_ret <= previous_end <= s <= j <= e and type(cross) is bool and
                ((lag == 1 and s <= t < j) if cross else e <= t), 'inconsistent frame boundaries')
        excluded = credit(f, z)
        # Deferred publication blocks the next guest slice. The final synchronous
        # return can pay both that pending wait and its own submission's wait.
        host_credit = pending + (0 if cross else excluded)
        pending = excluded if cross else 0
        completion = max(t, e)
        wall, spacing = t - r, completion - previous_end
        require(host_credit < wall and excluded < spacing, 'inconsistent interval duration')
        if count >= first:
            deferred += int(cross)
            engine = {} if upper_only else dict(cpu_ns=cpu * 1000)
            samples.append(dict(**engine, host_ns=wall - host_credit, spacing_ns=spacing - excluded,
                                return_wall_ns=wall, completion_wall_ns=spacing,
                                host_excluded_ns=host_credit, spacing_excluded_ns=excluded))
        previous_ret, previous_end = t, completion
    require(count == last and previous_ret == previous_end, 'missing frames or final drain')
    summary = dict(first=first, last=last, count=len(samples), frame_lag=lag, deferred=deferred,
                   metrics={k[:-3]: stats(row[k] for row in samples) for k in samples[0]})
    if rows:
        summary['rows'] = [dict(sequence=i, **row) for i, row in enumerate(samples, first)]
    return summary


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path, help='complete stderr log starting at sequence 1')
    parser.add_argument('--first', type=int, default=1, help='first sequence to include in metrics')
    parser.add_argument('--last', type=int, required=True, help='expected terminal sequence')
    parser.add_argument('--rows', action='store_true', help='include individual intervals in nanoseconds')
    args = parser.parse_args(argv)
    try:
        with args.log.open(encoding='utf-8') as lines:
            result = measure(lines, args.first, args.last, args.rows)
    except (OSError, ValueError, RecursionError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
