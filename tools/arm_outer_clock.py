"""Check unscored native owner-thread timings against live Metal receipts."""
import argparse
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import arm_host_time as host

TIMES = 'prefix_ns engine_ns dispatch_ns handler_ns capture_ns publication_ns wait_ns other_ns'.split()
COUNTS = 'calls quanta retries handlers captures publications waits'.split()
FIELDS = ['frame', 'valid'] + TIMES + COUNTS
MARKER = re.compile('ARM_OUTER ' + ' '.join(key + r'=([0-9]{1,19})' for key in FIELDS))
UPPER_TIMES = 'prefix_ns runtime_ns handler_ns capture_ns publication_ns wait_ns'.split()
UPPER_FIELDS = ['frame', 'valid'] + UPPER_TIMES + COUNTS + ['checked']
UPPER_MARKER = re.compile('ARM_UPPER ' + ' '.join(key + r'=([0-9]{1,19})' for key in UPPER_FIELDS))
DISPATCH = 'enter_ns leave_ns ret_enter_ns ret_leave_ns retry_ns dispatch_rest_ns'.split()
OTHER = 'to_scalar_ns to_dynamic_ns to_handler_ns from_handler_ns resume_gap_ns other_rest_ns'.split()
SPLIT = ['frame'] + DISPATCH + OTHER + ['checked', 'fast', 'fast_ns']
BOUNDARY = re.compile('ARM_BOUNDARIES ' + ' '.join(key + r'=([0-9]{1,19})' for key in SPLIT))


def gameplay_budget(samples):
    """Score both limits on the same drained return, including unclassified CPU time."""
    cpu, host_limit = 10_000_000, 16_000_000
    cpu_pass = sum(s['cpu_upper_ns'] <= cpu for s in samples)
    host_pass = sum(s['host_ns'] <= host_limit for s in samples)
    missed = [s['frame'] for s in samples
              if s['cpu_upper_ns'] > cpu or s['host_ns'] > host_limit]
    return dict(cpu_limit_ns=cpu, host_limit_ns=host_limit, cpu_pass=cpu_pass,
                host_pass=host_pass, joint_pass=len(samples) - len(missed),
                first_miss=missed[0] if missed else None, passed=bool(samples) and not missed)


def check_split(f, c, b):
    require = host.require
    for keys, total in [(DISPATCH, 'dispatch_ns'), (OTHER, 'other_ns')]:
        require(sum(b[key] for key in keys) == c[total], 'unbalanced ' + total)
    # The submission RET after capture is never a fast service return.
    fast, = host.numbers(f, 'fast_service_returns')
    require(fast == b['fast'] <= b['checked'] <= min(c['calls'], c['handlers']),
            'inconsistent checked returns')
    require(b['fast_ns'] <= c['engine_ns'], 'fast return exceeds engine time')
    for count, keys in [(fast, ['fast_ns']), (c['retries'], ['retry_ns']),
                        (b['checked'], ['ret_enter_ns', 'ret_leave_ns', 'resume_gap_ns']),
                        (c['calls'] - b['checked'], ['enter_ns', 'leave_ns']),
                        (c['handlers'], OTHER[:4])]:
        require(count or not any(b[k] for k in keys), 'boundary time without visits')


def measure(lines, first, last, rows=False, boundaries=False, *, upper_only=False):
    require = host.require
    require(1 <= first <= last, 'invalid measurement range')
    require(not (boundaries and upper_only), 'upper-only timing cannot resolve boundaries')
    fields, marker, times = ((UPPER_FIELDS, UPPER_MARKER, UPPER_TIMES) if upper_only
                             else (FIELDS, MARKER, TIMES))
    frames, clocks, details = [], [], []

    def observe():
        for line in lines:
            if upper_only and line.lstrip().startswith(('ARM_SERVICE', 'SERVICE_PROFILE',
                                                       'SERVICE_ID', 'SERVICE_INDEX_ACTIVE')):
                raise ValueError('unexpected service profiling in upper-only mode')
            if line.lstrip().startswith(('ARM_OUTER', 'ARM_UPPER')):
                match = marker.fullmatch(line.rstrip('\n'))
                require(match is not None, 'malformed outer clock')
                clock = dict(zip(fields, map(int, match.groups())))
                host.numbers(clock, *fields)
                require(clock['valid'] == 1 and clock['frame'] == len(clocks) + 1 <= last,
                        'invalid or stale outer clock')
                clocks.append(clock)
            elif line.lstrip().startswith('ARM_BOUNDARIES'):
                require(not upper_only, 'unexpected boundary clock')
                match = BOUNDARY.fullmatch(line.rstrip('\n'))
                require(match is not None, 'malformed boundary clock')
                b = dict(zip(SPLIT, map(int, match.groups())))
                host.numbers(b, *SPLIT)
                require(b['frame'] == len(details) + 1 == len(clocks), 'misplaced boundary clock')
                details.append(b)
            elif line.startswith('RT_FRAME '):
                # host.measure validates the same input, including duplicate fields.
                frames.append(json.loads(line.partition(' ')[2]))
            yield line

    base = host.measure(observe(), 1, last, rows=True, upper_only=upper_only)
    require(len(frames) == len(clocks) == last, 'missing outer clock')
    if boundaries or details:
        require(len(details) == last, 'missing boundary clock')
    samples = []
    pending = []
    carry = 0
    for f, c, wall in zip(frames, clocks, base['rows']):
        seq = wall['sequence']
        require(seq == 1 or not c['prefix_ns'], 'unexpected launch prefix')
        require(c['captures'] == 1 and c['calls'] > 0 and c['calls'] + c['retries'] == c['quanta'],
                'inconsistent dispatch or capture counts')
        # RT_FRAME counts quanta up to capture. The submission RET adds one
        # dispatch (and any retries) before the ARM_OUTER boundary.
        dispatches, = host.numbers(f, 'dispatches')
        carry += c['quanta'] - dispatches
        require(1 <= carry <= 1 + c['retries'], 'inconsistent pre-capture quanta')
        require(sum(c[key] for key in times) == wall['return_wall_ns'], 'unbalanced return interval')
        # A lagged publication joins on the next checked return. The final
        # synchronous submission can therefore have two waits in its interval.
        due = pending + ([] if f['cross_frame'] else [f])
        pending = [f] if f['cross_frame'] else []
        require(c['waits'] == c['publications'] == len(due), 'misplaced publication')
        for count, time in [('handlers', 'handler_ns'), ('waits', 'wait_ns'),
                            ('publications', 'publication_ns')]:
            require(c[count] or not c[time], 'time charged without visits')
        minimum = sum(max(0, p['gpu_complete_ns'] - p['join_ns']) for p in due)
        maximum = sum(p['retire_ns'] - p['join_ns'] for p in due)
        excluded = wall['host_excluded_ns']
        require(excluded <= minimum <= c['wait_ns'] <= maximum, 'inconsistent renderer wait')
        if details:
            b = details[seq - 1]
            check_split(f, c, b)
            c.update(b)
        if upper_only:
            c['fast'], = host.numbers(f, 'fast_service_returns')
            require(c['fast'] <= c['checked'] <= min(c['calls'], c['handlers']),
                    'inconsistent checked returns')
        if seq < first:
            continue
        # Only the platform/dynamic callback bodies are identifiable as payload.
        # Keep every unclassified guard, validation and exit in the CPU upper bound.
        if upper_only:
            upper = c['runtime_ns'] + c['prefix_ns']
        else:
            c['cpu_lower_ns'] = c['engine_ns'] + c['dispatch_ns']
            upper = c['cpu_lower_ns'] + c['other_ns'] + c['prefix_ns']
        wait_host = c['wait_ns'] - excluded
        require(upper + c['handler_ns'] + c['capture_ns'] + c['publication_ns'] + wait_host ==
                wall['host_ns'], 'inconsistent host interval')
        samples.append(dict(c, cpu_upper_ns=upper,
                            cpu_with_handlers_ns=upper + c['handler_ns'],
                            wait_host_ns=wait_host, gpu_excluded_ns=excluded,
                            host_ns=wall['host_ns'], spacing_ns=wall['spacing_ns'],
                            return_wall_ns=wall['return_wall_ns']))

    result = dict(diagnostic_only=True, first=first, last=last, count=len(samples),
                  gameplay_budget=gameplay_budget(samples),
                  frame_lag=base['frame_lag'],
                  metrics={key[:-3]: host.stats(r[key] for r in samples)
                           for key in samples[0] if key.endswith('_ns')},
                  totals={key: sum(r[key] for r in samples)
                          for key in COUNTS + (['checked', 'fast'] if details or upper_only else [])},
                  within_16ms={key[:-3]: sum(r[key] <= 16000000 for r in samples)
                               for key in ('cpu_lower_ns', 'cpu_upper_ns', 'cpu_with_handlers_ns')
                               if key in samples[0]},
                  within_20ms={key[:-3]: sum(r[key] <= 20000000 for r in samples)
                               for key in ('host_ns', 'spacing_ns')})
    if upper_only:
        result['cpu_timing'] = 'upper_only'
    if rows:
        result['rows'] = samples
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path, help='complete private stderr log starting at frame one')
    parser.add_argument('--first', type=int, default=1)
    parser.add_argument('--last', type=int, required=True, help='expected final sequence')
    parser.add_argument('--rows', action='store_true')
    parser.add_argument('--boundaries', action='store_true', help='require ARM_BOUNDARIES records')
    parser.add_argument('--upper-only', action='store_true', help='require ARM_UPPER without quantum timers')
    args = parser.parse_args()
    try:
        with args.log.open(encoding='utf-8') as lines:
            print(json.dumps(measure(lines, args.first, args.last, args.rows, args.boundaries,
                                     upper_only=args.upper_only), indent=2))
    except (OSError, ValueError, RecursionError) as exc:
        parser.error(str(exc))


if __name__ == '__main__':
    main()
