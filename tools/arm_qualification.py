"""Compare matched rendered replays without launching a guest or certifying readiness."""
import argparse
import json
from pathlib import Path
import statistics

import arm_runtime_criteria as criteria
from arm_host_time import numbers, require, stats
from arm_outer_clock import measure
from arm_startup import decode
from fex_bench import arm_report, check_lag, check_monitor, frames
from fex_compare import identity


def budget(rows, first, key, limit):
    values = [row[key] for row in rows[first-1:]]
    return dict(stats(values), samples=len(values), median_ms=statistics.median(values)/1e6,
                violations=sum(x > limit for x in values), total_ms=sum(values)/1e6,
                first_return_ms=rows[0][key]/1e6)


def evidence(run, candidate, diagnostic, first, last):
    options = decode((run / 'options.json').read_text())
    require(options.pop('PS5_FEX_TIMING', None) == str(int(diagnostic)), 'wrong timing mode')
    require(options.pop('PS5_EXPERIMENT_ARM_STATIC', None) == ('1' if candidate else None),
            'wrong selection mode')
    lines = (run / 'stderr.log').read_text().splitlines()
    admission = [i for i, s in enumerate(lines) if s.startswith('ARM_STATIC_OWNER ')]
    require(len(admission) == int(candidate), 'wrong owner')
    if candidate:
        require(lines[admission[0]] == 'ARM_STATIC_OWNER admitted=1' and
                not any(s.startswith(('RT_FRAME ', 'ARM_NATIVE ')) for s in lines[:admission[0]]),
                'missing or late admission')
    require(not any(s.startswith(('FEX_REPLAY ', 'FEX_COVERAGE ', 'ARM_PC_SAMPLE ', 'RT_SHADER_REQUEST'))
                    for s in lines), 'profiling or shader request')
    threads = arm_report(lines, first-1, last, counters_only=not diagnostic)['launch_threads']
    require(threads['workers'] > 0, 'no host workers')
    rows, markers = criteria.parse(lines, last, require_dispatch=diagnostic,
                                   allow_overflow_before=first)
    steps = list(criteria.dispatches(rows))
    require(not rows['ARM_NATIVE'][-1][6], 'native rejection')
    # Compare cumulative guest charges and services, allowing different routing.
    work = [(f[1], f[22]) for f in rows['FEX_FRAME']]
    require(all(a[1] <= b[1] for a, b in zip(work, work[1:])), 'decreasing service count')
    if diagnostic:
        require(rows['ARM_OWNER'], 'missing owner evidence')
        owner = criteria.ownership(rows, steps)
        require(owner['runs'] > rows['ARM_OWNER'][first-2][1], 'no gameplay owner runs')
        report = dict(ownership=owner, dispatch=criteria.reconcile(rows, steps))
        for key, subset in [('first_return', steps[:1]), ('window', steps[first-1:]), ('session', steps)]:
            share = criteria.share(subset)
            require(share['total_charges'], 'no guest work')
            share['fex_instruction_pct'] = 100 * share['fex_retired'] / share['total_charges']
            report[key] = share
    else:
        require(not rows['ARM_DISPATCH'] and not rows['ARM_OWNER'], 'instrumented timing')
        require(options.pop('PS5_EXPERIMENT_ARM_OUTER_UPPER', None) == '1', 'missing upper clock')
        timing = measure(lines, 1, last, rows=True, upper_only=True)
        require(timing['frame_lag'] == 1, 'invalid timing lag')
        report = dict(service_charges=work[-1][1] - work[first-2][1],
                      fast_service_returns=sum(row['fast'] for row in timing['rows'][first-1:]),
                      checked_compilation=criteria.compile_cost(rows['FEX_COMPILE'], markers['ARM_WARM']),
                      cpu_upper=budget(timing['rows'], first, 'cpu_upper_ns', 10_000_000),
                      adjusted_host=budget(timing['rows'], first, 'host_ns', 16_000_000))
    report['diagnostic_threads' if diagnostic else 'timing_threads'] = threads
    return report, work, options, threads['workers'], steps


def compare(trained, static, trained_diagnostic, static_diagnostic, *, window=None):
    runs = trained, static, trained_diagnostic, static_diagnostic
    receipts = [(run / 'stderr.log').stat() for run in runs]
    require(len({(s.st_dev, s.st_ino) for s in receipts}) == 4, 'repeated replay')
    expected = identity(trained)
    inputs, terminal, records, captures = expected
    load, skip, count, lag = numbers(inputs, 'load', 'skip', 'frames', 'frame_lag')
    last = load + skip + count - 1
    first = load + skip if window is None else window[0]
    require(load >= 2 and lag == 1 and inputs.get('image') and inputs.get('shaders') and
            load + skip <= first <= last == len(records) and (window is None or last == window[1]),
            'invalid gameplay window')
    require(terminal.get('executed') is True and terminal.get('source_unchanged') is True and
            terminal.get('reason') == 'live_frame_limit' and terminal.get('submissions_returned') == last,
            'incomplete rendered session')
    rendered = frames(trained / 'stderr.log')
    check_lag(rendered, 1)
    require(all(f['nonblack_pixels'] > 0 for f in rendered[first-1:]), 'empty gameplay frame')
    result = dict(diagnostic_only=True, first=first, last=last, captures=len(captures),
                  trained={}, static={})
    routes = {}
    for diagnostic, pair in [(False, (trained, static)), (True, (trained_diagnostic, static_diagnostic))]:
        for name, run in zip(('trained', 'static'), pair):
            if run != trained:
                require(identity(run) == expected, 'input, guest, service or capture mismatch')
            context = decode((run / 'context.json').read_text())
            require(context.get('model') and 'AC Power' in context['power_source'], 'missing host evidence')
            if not diagnostic:
                samples = rendered if run == trained else frames(run / 'stderr.log')
                with (run / 'load.jsonl').open() as monitor:
                    check_monitor(map(decode, monitor), samples[load-1]['resume_ns'], samples[0]['retire_ns'])
            report, work, options, workers, steps = evidence(run, name == 'static', diagnostic, first, last)
            # Different owner inventories may route the same work differently. Within
            # each inventory, require the traced path to reproduce the timing run.
            require(routes.setdefault(name, steps) == steps, 'instrumentation changed dispatch counts')
            signature = work, options, workers, context['model']
            if run == trained:
                baseline = signature
            require(signature == baseline, 'guest work, options, workers or host changed')
            result[name].update(report)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('trained', 'static', 'trained_diagnostic', 'static_diagnostic'):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    try:
        report = compare(**vars(args), window=(1822, 1940))
    except (OSError, ValueError, KeyError, TypeError, AttributeError, RecursionError):
        parser.error('incomplete or inconsistent replay evidence')
    print(json.dumps(report, indent=2))
