"""Assess the #1099 cold replay and one optional C10 warm log. No launch or rollout."""
import argparse
import json
import math
from pathlib import Path

from arm_host_time import numbers, require, unique
from arm_startup import decode


def recipes(lines):
    """C10 reports metadata reuse. Even a hit recompiles every executable word."""
    sessions, loads = [], []
    for line in lines:
        if not line.startswith(('ARM_RECIPE ', 'ARM_RECIPE_SESSION ')):
            continue
        tag, *fields = line.split()
        row = unique([field.split('=', 1) for field in fields])
        if tag == 'ARM_RECIPE_SESSION':
            sessions.append(row)
        elif row.get('phase') == 'load':
            loads.append(row)
    require(len(sessions) <= 1 and len(loads) <= 1, 'expected one warm launch')
    if not sessions or not loads:
        return None
    session, load = sessions[0], loads[0]
    status = load.get('status')
    require(status in ('hit', 'missing', 'image', 'invalid', 'incompatible', 'busy', 'io',
                       'disabled', 'corrupt'), 'unknown recipe outcome')
    reads, offered, used, ns = numbers({k: int(v) for k, v in session.items()},
                                      'reads', 'offered', 'hinted', 'prepare_ns')
    attempts, count, size = numbers({k: int(v) for k, v in load.items() if k not in ('phase', 'status')},
                                    'reads', 'records', 'metadata_bytes')
    require((attempts, count) == (reads, offered) and used <= offered and
            ((reads == 1 and offered and size) if status == 'hit' else not used),
            'inconsistent recipe reuse')
    return dict(status=status, offered=offered, hinted=used, metadata_bytes=size, prepare_ns=ns)


def assess(report, warm_lines=()):
    gates, observed = {}, {}

    def gate(name, ok):
        gates[name] = 'incomplete' if ok is None else 'pass' if ok else 'fail'

    def metric(row, key):
        value = row.get(key)
        require(type(value) in (int, float) and math.isfinite(value) and value >= 0,
                'invalid ' + key)
        return value

    retired, returns = numbers(report, 'retired', 'cold_returns')
    observed['retired'] = retired
    full = report.get('complete') is True and retired == returns == 1940
    # C8 sets parity=False for an unfinished session, even without a divergence.
    match = [report.get(k) for k in ('parity', 'matching_guest', 'matching_files')]
    gate('replay', None)
    if full:
        if any(v is False for v in match) or report.get('first_frame_difference') is not None:
            gate('replay', False)
        elif all(v is True for v in match):
            gate('replay', True)
    gate('checkpoints', numbers(report, 'captures') == [15] if full and 'captures' in report else None)
    gate('first_touch', report.get('compiled_before_guest') if report.get('trace_complete') is True else None)
    clocks = full and report.get('timing_verified') is True
    gate('lag_one_and_drain', numbers(report, 'frame_lag') == [1] if clocks and 'frame_lag' in report else None)

    for name, first, last in [('startup', 1, 1), ('gameplay', 1822, 1940), ('session', 1, 1940)]:
        row = report.get(name, {})
        key = 'dispatch_' + name
        gate(key, None)
        if not (full or (name == 'startup' and retired)) or 'worst_call_pct' not in row:
            continue
        calls, entries, bad, worst = numbers(row, 'checked_calls', 'invocations', 'call_violations', 'worst_frame')
        peak = metric(row, 'worst_call_pct')
        length = last-first+1
        require(entries+calls and bad <= length and first <= worst <= last and
                100*calls/(entries+calls) <= peak <= 100 and bool(bad) == (peak >= 1),
                'inconsistent checked dispatch counts')
        observed[key] = dict(checked_calls=calls, invocations=entries, pct=100*calls/(entries+calls),
                             passing=length-bad, frames=length, worst_frame=worst, worst_pct=peak)
        gate(key, bad == 0 and 100*calls < entries+calls)
        guest, native, fex = numbers(row, 'guest', 'cold_native', 'fex_retired')
        require(guest and native+fex <= guest, 'invalid guest charges')
        observed[key].update(guest=guest, native=native, fex_retired=fex)
        if name == 'gameplay':
            gate('native_owner', entries > 0 and native > 0)

    # Native spans end at retirements. Checked clocks end at guest returns.
    # A component can establish a miss. Never add them or certify the union.
    for name, native, checked, limit in [
            ('preparation', 'native_to_first_flip_ms', 'checked_first_return_ms', 70),
            ('compilation_stalls', 'native_largest_later_ms', 'checked_largest_later_ms', 16)]:
        values = {k: metric(report, k) for k in (native, checked) if report.get(k) is not None}
        observed.update(values)
        missed = any(v >= limit if name == 'preparation' else v > limit for v in values.values())
        gate(name, False if missed else None)

    for key, limit in [('cpu_upper', 10), ('host', 16)]:
        gate(key, None)
        if not clocks or key not in report:
            continue
        row = report[key]
        summary = {k: metric(row, k) for k in ('mean_ms', 'median_ms', 'p95_ms', 'max_ms')}
        bad, = numbers(row, 'violations')
        require(bad <= 119 and (summary['max_ms'] > limit) == bool(bad) and
                summary['median_ms'] <= summary['p95_ms'] <= summary['max_ms'] and
                summary['mean_ms'] <= summary['max_ms'], 'inconsistent per-frame timing')
        observed[key] = dict(summary, passing=119-bad, frames=119)
        if gates['lag_one_and_drain'] == 'pass' and report.get('gameplay_frames') == 119:
            gate(key, bad == 0)
    for key in ('selection_to_flip_ms', 'returns_per_second', 'wait_host_ms'):
        if report.get(key) is not None:
            observed[key] = metric(report, key)

    warm = recipes(warm_lines)
    observed['warm_recipes'] = warm
    gate('recipe_used', warm['hinted'] > 0 if warm else None)
    gate('machine_code_reused', False if warm else None)
    # C8 cannot attest the initial filesystem, thread CPU mapping denominator,
    # release validation, switched sessions or a pinned warm replay.
    for key in ('native_owner', 'empty_initial_inputs', 'mapping_cpu', 'ordinary_validation',
                'host_threads_and_waits', 'restart_switch_update_cancel', 'matched_release_runs',
                'warm_replay_and_owner'):
        gates.setdefault(key, 'incomplete')
    return dict(status='failed' if 'fail' in gates.values() else 'incomplete',
                diagnostic_only=True, gates=gates, observed=observed)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('report', type=Path, help='JSON from arm_cold_report.py')
    parser.add_argument('--warm-log', type=Path, help='one C10 warm stderr log')
    args = parser.parse_args()
    try:
        cold = decode(args.report.read_text())
        if args.warm_log:
            with args.warm_log.open() as lines:
                result = assess(cold, lines)
        else:
            result = assess(cold)
    except (OSError, ValueError, TypeError, KeyError, OverflowError, AttributeError):
        parser.error('invalid aggregate evidence')
    print(json.dumps(result, indent=2))
    raise SystemExit(1)  # C8 and C10 alone cannot qualify a release.
