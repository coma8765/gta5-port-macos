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


def measure(lines, first, last, rows=False):
    require = host.require
    require(1 <= first <= last, 'invalid measurement range')
    frames, clocks = [], []

    def observe():
        for line in lines:
            if line.lstrip().startswith('ARM_OUTER'):
                match = MARKER.fullmatch(line.rstrip('\n'))
                require(match is not None, 'malformed outer clock')
                clock = dict(zip(FIELDS, map(int, match.groups())))
                host.numbers(clock, *FIELDS)
                require(clock['valid'] == 1 and clock['frame'] == len(clocks) + 1 <= last,
                        'invalid or stale outer clock')
                clocks.append(clock)
            elif line.startswith('RT_FRAME '):
                # host.measure validates the same input, including duplicate fields.
                frames.append(json.loads(line.partition(' ')[2]))
            yield line

    base = host.measure(observe(), 1, last, rows=True)
    require(len(frames) == len(clocks) == last, 'missing outer clock')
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
        require(sum(c[key] for key in TIMES) == wall['return_wall_ns'], 'unbalanced return interval')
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
        if seq < first:
            continue
        # Only the platform/dynamic callback bodies are identifiable as payload.
        # Keep every unclassified guard, validation and exit in the CPU upper bound.
        lower = c['engine_ns'] + c['dispatch_ns']
        upper = lower + c['other_ns'] + c['prefix_ns']
        wait_host = c['wait_ns'] - excluded
        require(upper + c['handler_ns'] + c['capture_ns'] + c['publication_ns'] + wait_host ==
                wall['host_ns'], 'inconsistent host interval')
        samples.append(dict(c, cpu_lower_ns=lower, cpu_upper_ns=upper,
                            cpu_with_handlers_ns=upper + c['handler_ns'],
                            wait_host_ns=wait_host, gpu_excluded_ns=excluded,
                            host_ns=wall['host_ns'], spacing_ns=wall['spacing_ns'],
                            return_wall_ns=wall['return_wall_ns']))

    result = dict(diagnostic_only=True, first=first, last=last, count=len(samples),
                  frame_lag=base['frame_lag'],
                  metrics={key[:-3]: host.stats(r[key] for r in samples)
                           for key in samples[0] if key.endswith('_ns')},
                  totals={key: sum(r[key] for r in samples) for key in COUNTS},
                  within_16ms={key[:-3]: sum(r[key] <= 16000000 for r in samples)
                               for key in ('cpu_lower_ns', 'cpu_upper_ns', 'cpu_with_handlers_ns')},
                  within_20ms={key[:-3]: sum(r[key] <= 20000000 for r in samples)
                               for key in ('host_ns', 'spacing_ns')})
    if rows:
        result['rows'] = samples
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path, help='complete private stderr log starting at frame one')
    parser.add_argument('--first', type=int, default=1)
    parser.add_argument('--last', type=int, required=True, help='expected final sequence')
    parser.add_argument('--rows', action='store_true')
    args = parser.parse_args()
    try:
        with args.log.open(encoding='utf-8') as lines:
            print(json.dumps(measure(lines, args.first, args.last, args.rows), indent=2))
    except (OSError, ValueError, RecursionError) as exc:
        parser.error(str(exc))


if __name__ == '__main__':
    main()
