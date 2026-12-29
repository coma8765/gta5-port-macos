"""Check ARM runtime counters from a single run without launching the application.

    python3 tools/arm_runtime_criteria.py stderr.log --first 5 --last 30
    python3 tools/arm_runtime_criteria.py session.log --coverage
    python3 tools/arm_runtime_criteria.py RUN/stderr.log --arm-case cold --build BUILD

A cold or warm preflight exits 1 when unsupported. An optimized replay
exits 0 for a verified control, independent of measured target misses.
No preflight or prelinked control can certify cold execution.

Coverage compares precompiled guest instruction charges against all charges
in the last live engine. It is independent of the per-frame dispatch criteria.

Use --require-dispatch for a dispatch diagnostic build. Every frame must
have both counters and an event trace when either record is present.
An owner event requires matching cumulative ARM_OWNER counts on every
frame. Normal builds can report ownership without dispatch diagnostics.
The inclusive window is reported separately. Every frame from 1 through the
expected final frame must pass, including startup. Output is aggregate JSON.
Exit 0 means the recorded criteria passed, 1 indicates a missed target and
2 means incomplete or inconsistent evidence. A counters-only run cannot
verify deadline reads. Compilation excludes offline generation and unrelated
startup costs. These counters cannot certify application correctness or FPS.
"""
import argparse
import json
from pathlib import Path
import sys


class Invalid(ValueError):
    pass


def require(ok, reason):
    if not ok:
        raise Invalid(reason)


def uint(token):
    require(len(token) <= 20 and token.isascii() and token.isdecimal() and int(token) < 2**64,
            'expected an unsigned 64-bit counter')
    return int(token)


DISPATCH = ('local', 'tails', 'lookup_hits', 'lookup_misses', 'outer', 'entries',
            'checked', 'retries', 'empty', 'reference')
# The base FEX schema may include four link counters and four checked IR counters.
WIDTHS = {'ARM_NATIVE': (9,), 'FEX_FRAME': (29, 33, 37), 'FEX_COMPILE': (5,),
          'ARM_OWNER': (4,),
          'ARM_DISPATCH': (1 + len(DISPATCH),), 'ARM_DISPATCH_TRACE': (2,),
          'ARM_DEADLINE': (3,), 'ARM_DUE': (3,)}
FIELDS = {'ARM_WARM': {'regions', 'compile_ns', 'bytes', 'wall_ns'},
          'FEX_DEADLINE_500X': {'interval', 'polls', 'skipped'}}


def trace_counts(seq, events, *, ownership=False):
    # Reduce private events immediately. A retry is one checked call, and
    # can also be empty. Stops and services can enter D without a fallback.
    if events == '-':
        events = ''
    d, o, a, f, z, r, e, u = (events.count(key) for key in 'DOAFZREU')
    require((not events or events.startswith(('D', 'O'))) and d+o+a+f+z+r+e+u == len(events) and
            not any(pair in events for pair in ('OR', 'OE', 'DR', 'DE', 'AR', 'AE', 'UR', 'UE')),
            'invalid ARM_DISPATCH_TRACE events')
    counts = uint(seq), d, a, f+z+r+e, r+e, z+e, u
    if not ownership:
        return counts  # Same layout as the ARM_DISPATCH fields used by the fixture.
    # Only first attempts under O are owner requests. Retries still count
    # as checked calls, as do all attempts under the checked adapter D.
    requests = f+z if o else 0
    if o and d:
        native = False
        requests = 0
        for event in events:
            if event in 'OD':
                native = event == 'O'
            elif native and event in 'FZ':
                requests += 1
    return (*counts, o, requests)


def parse(lines, last, require_dispatch=False, *, allow_overflow_before=1):
    rows = {key: [] for key in WIDTHS}
    markers = {}
    for line in lines:
        parts = line.split()
        if not parts:
            continue
        tag, fields = parts[0], parts[1:]
        if tag in WIDTHS:
            series = rows[tag]
            require(len(fields) in WIDTHS[tag], 'invalid ' + tag + ' width')
            if tag != 'ARM_DISPATCH_TRACE':
                row = tuple(map(uint, fields))
            elif fields[1].startswith('?') and uint(fields[0]) < allow_overflow_before:
                # DispatchTrace::record marks a saturated buffer. Never infer event
                # counts from the prefix. The regular criteria require full traces.
                require(len(fields[1]) == 1 << 22 and not set(fields[1][1:]) - set('DOAFZREU'),
                        'invalid dispatch overflow')
                row = (uint(fields[0]),) + (None,) * 8
            else:
                row = trace_counts(*fields, ownership=True)
            require(not series or len(row) == len(series[0]), 'changing ' + tag + ' width')
            # Partial deadline telemetry can report observed reads, never a pass.
            previous = series[-1][0] if series else 0
            require(previous < row[0] <= last, 'unexpected ' + tag + ' sequence')
            series.append(row)
        elif tag in FIELDS:
            require(tag not in markers, 'duplicate ' + tag)
            values = {}
            for field in fields:
                key, _, value = field.partition('=')
                require(key in FIELDS[tag] and key not in values, 'invalid ' + tag + ' field')
                values[key] = uint(value)
            require(values.keys() == FIELDS[tag], 'missing ' + tag + ' fields')
            markers[tag] = values
    for tag in ('ARM_NATIVE', 'FEX_FRAME', 'FEX_COMPILE'):
        require(len(rows[tag]) == last, 'incomplete ' + tag)
    if require_dispatch or rows['ARM_DISPATCH'] or rows['ARM_DISPATCH_TRACE']:
        for tag in ('ARM_DISPATCH', 'ARM_DISPATCH_TRACE'):
            require(len(rows[tag]) == last, 'incomplete ' + tag)
    if rows['ARM_OWNER'] or any(trace[7] for trace in rows['ARM_DISPATCH_TRACE']):
        require(len(rows['ARM_OWNER']) == last, 'incomplete ARM_OWNER')
    require('ARM_WARM' in markers, 'missing ARM_WARM')
    return rows, markers


def dispatches(rows):
    previous = (0,) * 11
    for arm, fex in zip(rows['ARM_NATIVE'], rows['FEX_FRAME'], strict=True):
        current = arm[1:] + fex[1:4]
        delta = [a-b for a, b in zip(current, previous, strict=True)]
        probes, entries, charges, blocks, checks, rejected, residual, _, total, native, calls = delta
        require(min(delta) >= 0 and entries <= min(probes, charges, blocks) and
                bool(entries) == bool(charges) and rejected <= checks and
                charges + residual <= native <= total and (calls or not residual),
                'inconsistent ARM or FEX counters')
        require(entries + calls > 0, 'zero dispatch denominator')
        yield arm[0], entries, calls, charges, residual, total
        previous = current


def share(frames):
    entries = calls = failures = 0
    generated = retired = charged = no_progress = 0
    peak, numerator, denominator = None, 0, 1
    for seq, arm, fex, arm_work, fex_work, total in frames:
        count = arm + fex
        entries += arm
        calls += fex
        generated += arm_work
        retired += fex_work
        charged += total
        # A productive ExecuteThread call must retire at least one instruction.
        # Surplus work on one frame cannot account for attempts on another.
        no_progress += max(0, fex - fex_work)
        failures += 100 * fex >= count
        # Use integer comparisons even for ratios indistinguishable in binary64.
        if peak is None or fex * denominator > numerator * count:
            peak, numerator, denominator = seq, fex, count
    return dict(frames=len(frames), arm_entries=entries, fex_calls=calls,
                generated_charges=generated, fex_retired=retired, total_charges=charged,
                fex_zero_retirement_min=no_progress,
                fex_pct=100*calls/(entries+calls), worst_pct=100*numerator/denominator,
                worst_frame=peak, worst_calls=numerator, worst_dispatches=denominator,
                frames_at_or_above_1pct=failures, passed=failures == 0)


def reconcile(rows, frames):
    # Dispatch diagnostics reset on every report. ARM_NATIVE and FEX_FRAME
    # accumulate. Internal branches/lookup probes never enter the ratio.
    totals = dict.fromkeys(DISPATCH, 0)
    reference = 0
    for frame, fex, stats, trace in zip(frames, rows['FEX_FRAME'], rows['ARM_DISPATCH'],
                                       rows['ARM_DISPATCH_TRACE'], strict=True):
        seq, entries, calls, _, retired, _ = frame
        if trace[1] is not None:
            require(stats[5:] == trace[1:7], f'dispatch trace mismatch at frame {seq}')
        _, arm, checked, retries, empty, fallback = stats[5:]
        require((arm, checked, fallback) == (entries, calls, fex[19] - reference) and
                max(retries, empty) <= checked and checked - empty <= retired and
                bool(checked - empty) == bool(retired),
                f'dispatch counter mismatch at frame {seq}')
        reference = fex[19]
        for key, value in zip(DISPATCH, stats[1:], strict=True):
            totals[key] += value
    result = dict(frames=len(frames), **totals)
    overflow = [t[0] for t in rows['ARM_DISPATCH_TRACE'] if t[1] is None]
    if overflow:
        result['counter_only_frames'] = overflow
    return result


def ownership(rows, frames):
    previous = (0, 0, 0)
    for owner, frame in zip(rows['ARM_OWNER'], frames, strict=True):
        seq, _, calls, _, retired, _ = frame
        runs, adapter, requests = (a-b for a, b in zip(owner[1:], previous, strict=True))
        require(runs >= 0 and adapter >= 0 and runs + adapter > 0 and
                0 <= requests <= calls and (runs or not requests) and
                (adapter or (bool(requests) == bool(calls) and retired <= requests)),
                f'inconsistent ARM_OWNER counters at frame {seq}')
        if rows['ARM_DISPATCH_TRACE'] and rows['ARM_DISPATCH_TRACE'][seq-1][1] is not None:
            trace = rows['ARM_DISPATCH_TRACE'][seq-1]
            require((runs, adapter, requests) == (trace[7], trace[1], trace[8]),
                    f'owner trace mismatch at frame {seq}')
            # With no adapter slice, every productive checked attempt
            # must return to the owner after exactly one instruction.
            require(adapter or retired == calls - trace[5],
                    f'owner fallback exceeded one instruction at frame {seq}')
        previous = owner[1:]
    return dict(runs=previous[0], adapter=previous[1], requests=previous[2])


def compile_cost(rows, warm):
    _, regions, first, size, _ = rows[0]
    require(warm['regions'] <= regions and warm['bytes'] <= size and
            warm['compile_ns'] <= min(first, warm['wall_ns']), 'inconsistent ARM_WARM')
    # CompileNS is cumulative. The warm wall interval already contains its compilation.
    initial = first - warm['compile_ns'] + warm['wall_ns']
    peak = failures = 0
    frame = None
    for a, b in zip(rows, rows[1:]):
        require(all(x <= y for x, y in zip(a[1:], b[1:], strict=True)), 'decreasing FEX_COMPILE')
        elapsed = b[2] - a[2]
        if frame is None or elapsed > peak:
            peak, frame = elapsed, b[0]
        failures += elapsed > 16_000_000
    return dict(frame_one_compile_ns=first, warm_compile_ns=warm['compile_ns'],
                warm_wall_ns=warm['wall_ns'], initial_ns=initial,
                initial_under_70ms=initial < 70_000_000, later_frames=len(rows)-1,
                later_peak_ns=peak, later_peak_frame=frame, later_over_16ms=failures,
                passed=initial < 70_000_000 and not failures)


def deadlines(rows, shutdown, last):
    def detail(series):
        if not series:
            return None
        return dict(frames=len(series), reads=sum(r[1] for r in series),
                    bypasses=sum(r[2] for r in series))

    arm, due = detail(rows['ARM_DEADLINE']), detail(rows['ARM_DUE'])
    if (shutdown and shutdown['polls']) or any(s and s['reads'] for s in (arm, due)):
        status = 'fail'
    elif shutdown and shutdown['interval'] and all(s and s['frames'] == last for s in (arm, due)):
        status = 'pass'
    else:
        status = 'unknown'
    return dict(status=status, arm_deadline=arm, arm_due=due, fex_shutdown=shutdown)


def assess(lines, first, last, *, require_dispatch=False):
    try:
        require(type(first) is int and type(last) is int and 1 <= first <= last < 2**64,
                'invalid frame bounds')
        rows, markers = parse(lines, last, require_dispatch)
        frames = list(dispatches(rows))
        all_frames = share(frames)
        compile_report = compile_cost(rows['FEX_COMPILE'], markers['ARM_WARM'])
        evidence = deadlines(rows, markers.get('FEX_DEADLINE_500X'), last)
        status = 'pass' if evidence['status'] == 'pass' else 'unverified'
        if not all_frames['passed'] or not compile_report['passed'] or evidence['status'] == 'fail':
            status = 'fail'
        report = dict(status=status, first=first, last=last, all_frames=all_frames,
                      first_return=share(frames[:1]), window=share(frames[first-1:]),
                      compilation=compile_report, deadlines=evidence)
        if rows['ARM_DISPATCH']:
            report['dispatch'] = reconcile(rows, frames)
        if rows['ARM_OWNER']:
            report['ownership'] = ownership(rows, frames)
        return report
    except Invalid as exc:
        return dict(status='unverified', reason=str(exc))


def coverage(lines):
    """Read one final session sample, excluding any qualification engines."""
    rows = None
    try:
        for line in lines:
            if line.startswith('CPU_BACKEND '):
                rows = {} if line.strip() == 'CPU_BACKEND native-arm64' else None
            if rows is None or not line.startswith(('ARM_NATIVE ', 'ARM_OWNER ', 'FEX_FRAME ')):
                continue
            name, *fields = line.split()
            require(name not in rows and len(fields) in WIDTHS[name], 'ambiguous or malformed ' + name)
            rows[name] = tuple(map(uint, fields))
        require(rows is not None and len(rows) == 3, 'missing live CPU counters')
        arm, owner, fex = (rows[key] for key in ('ARM_NATIVE', 'ARM_OWNER', 'FEX_FRAME'))
        require(arm[0] == owner[0] == fex[0], 'mismatched CPU samples')
        (frame,) = dispatches({'ARM_NATIVE': [arm], 'FEX_FRAME': [fex]})
        ownership({'ARM_OWNER': [owner], 'ARM_DISPATCH_TRACE': []}, [frame])
        total, compiled, checked = fex[1], arm[3], arm[7]
        require(total > 0 and arm[5] > 0, 'missing charges or image validation')
        passed = owner[1] > 0 and not arm[6] and 100*compiled >= 98*total
        return dict(status='pass' if passed else 'fail', sequence=arm[0], owner_runs=owner[1],
                    adapter_runs=owner[2], rejected=arm[6], total=total, precompiled=compiled,
                    fex=checked, other=total-compiled-checked, precompiled_pct=100*compiled/total)
    except Invalid as exc:
        return dict(status='unverified', reason=str(exc))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                     allow_abbrev=False)
    parser.add_argument('stderr_log', type=Path)
    parser.add_argument('--coverage', action='store_true',
                        help='check 98%% precompiled guest charges in a single final session sample')
    parser.add_argument('--first', type=int)
    parser.add_argument('--last', type=int)
    parser.add_argument('--require-dispatch', action='store_true',
                        help='require per-frame dispatch counters and matching event traces')
    parser.add_argument('--arm-case', choices=('cold', 'warm', 'optimized'))
    parser.add_argument('--build', type=Path)
    parser.add_argument('--cache-root', type=Path)
    parser.add_argument('--reference', type=Path)
    args = parser.parse_args(argv)
    if args.arm_case:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import arm_startup
        if not args.build or args.coverage or args.require_dispatch:
            parser.error('--arm-case requires --build and standalone evidence')
        try:
            if args.arm_case == 'optimized':
                if args.cache_root or not args.reference or args.first is None or args.last is None:
                    parser.error('optimized needs --reference DIR --first N --last N')
                report = arm_startup.control(args.build, args.stderr_log, args.reference, args.first, args.last, assess)
            else:
                if args.reference or args.first is not None or args.last is not None:
                    parser.error('preflights cannot score frames')
                report = arm_startup.verify_preflight(args.build, args.stderr_log, args.arm_case, args.cache_root)
        except (OSError, ValueError, KeyError, TypeError, AttributeError, RecursionError) as exc:
            report = dict(status='unverified', reason=str(exc) if type(exc) is ValueError else 'invalid evidence')
        print(json.dumps(report, sort_keys=True, allow_nan=False))
        return {'control': 0, 'unsupported': 1, 'unverified': 2}[report['status']]
    if args.build or args.reference or args.cache_root:
        parser.error('build and cache evidence require --arm-case')
    if args.coverage:
        if args.first is not None or args.last is not None or args.require_dispatch:
            parser.error('--coverage cannot be combined with frame criteria')
    elif args.first is None or args.last is None:
        parser.error('--first and --last are required for frame criteria')
    try:
        with args.stderr_log.open(encoding='utf-8', errors='replace') as lines:
            report = coverage(lines) if args.coverage else assess(lines, args.first, args.last, require_dispatch=args.require_dispatch)
    except OSError:
        report = dict(status='unverified', reason='cannot read stderr log')
    print(json.dumps(report, sort_keys=True, allow_nan=False))
    return {'pass': 0, 'fail': 1, 'unverified': 2}[report['status']]


if __name__ == '__main__':
    sys.exit(main())
