"""Capture independent diagnostic runs, then freeze or compare them offline.

Use a new private directory outside the repository. The worker receives no
reference path or records. Only capture launches a process.
"""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess
import sys

import analyze_gpu_submission as gpu
from arm_runtime_criteria import coverage, uint
from fex_bench import check_backend
from ssh_bench import digest, host_lock, native_log


class Inconclusive(ValueError):
    pass


def require(condition, reason):
    if not condition:
        raise Inconclusive(reason)


def evidence(path, packet):
    # Bind the logs to this specific, checksummed archive at capture time.
    logs = dict(stdout=digest(path / 'stdout.log'), stderr=digest(path / 'stderr.log'))
    if packet:
        return dict(**logs, packet=digest(path / 'submission.ps5s'))
    with (path / 'guest.ps5state').open('rb') as file:
        file.seek(-32, os.SEEK_END)
        return dict(**logs, archive=file.read().hex())


def fingerprint(value):
    require(re.fullmatch('[a-f0-9]{64}', value), 'invalid digest')
    return value


def selection(path):
    report = json.loads(path.read_bytes())
    require(report['schema_version'] == 1 and report['track'] == 'inspect' and
            report['status'] == 'pass' and report['executed'] is False, 'invalid inspection')
    return fingerprint(report['executable_sha256'])


def stimulus(path):
    """Create once per comparison, separately from all evidence and workers."""
    if not path.exists():
        with open(path, 'xb', opener=lambda name, flags: os.open(name, flags, 0o600)) as out:
            out.write(os.urandom(8))
    require(not path.is_symlink() and path.is_file() and path.stat().st_uid == os.getuid()
            and not path.stat().st_mode & 0o077 and path.stat().st_size == 8,
            'expected a private replay input')
    return path.read_bytes()


def capture(args):
    root = args.output.resolve()
    if args.first_packet:
        require(args.source.is_file() and not args.stimulus, 'first packet requires a package and no stimulus')
        trigger, count = 'packet', 1
    else:
        require(args.stimulus, 'checkpoint capture requires --stimulus')
        trigger = 'calls' if args.calls is not None else 'submission'
        count = args.calls if trigger == 'calls' else args.submissions
    for path in (root, args.stimulus):
        if path is None:
            continue
        path = path.resolve()
        require(not path.is_relative_to(Path(__file__).resolve().parents[1]) and
                not path.is_relative_to(args.source.resolve()), 'choose private output outside the source trees')
    require(0 < count < 2**64 and re.fullmatch(r'[a-f0-9]{40}(?:[a-f0-9]{24})?', args.revision),
            'expected a positive trigger and full revision')
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
    worker, source = args.worker.resolve(strict=True), args.source.resolve(strict=True)
    with host_lock(wait=args.wait) as lease:
        seed = stimulus(args.stimulus) if args.stimulus else b''
        root.mkdir(mode=0o700)

        def run(command, *, data=b'', **kwargs):
            return subprocess.run(command, env=env, input=data,
                                  pass_fds=(lease.fileno(),), timeout=480, **kwargs)

        run(['/usr/bin/codesign', '--verify', '--strict', worker],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        # Directory inputs are bound by the exact loaded module snapshots in
        # the worker. Avoid traversing assets that were never opened.
        package = digest(source) if source.is_file() else None
        inputs = dict(package=package, worker=digest(worker), stimulus=sha256(seed).hexdigest(), runs=[])
        with (root / 'inspect.json').open('xb') as out:
            run([args.ps5run, 'inspect', source, '--json'], stdout=out, stderr=subprocess.DEVNULL, check=True)
        executable = selection(root / 'inspect.json')
        env.update(PS5_SELECTED_EXECUTABLE_SHA256=executable, PS5_FEX_TIMING='1',
                   PS5_EXPERIMENT_ARM_STATIC='1')
        for name in ('1', '2'):
            path = root / name
            path.mkdir(mode=0o700)
            with (path / 'stdout.log').open('xb') as out, (path / 'stderr.log').open('xb') as err:
                if args.first_packet:
                    # The existing snapshot intentionally stops before GPU execution.
                    result = run([worker, source, '--auto', '--capture-submission', path / 'submission.ps5s'],
                                 stdout=out, stderr=err)
                    require(result.returncode == 1, 'expected pending packet')
                else:
                    run([worker, source, '--auto', '--native-checkpoint', '--stop-after-checkpoint',
                         '--checkpoint-save', path / 'guest.ps5state', '--checkpoint-after-' + trigger,
                         str(count)], data=seed, stdout=out, stderr=err, check=True)
            require(digest(worker) == inputs['worker'], 'worker changed during capture')
            inputs['runs'].append(evidence(path, args.first_packet))
        require(not package or package == digest(source), 'package changed during capture')
        inputs.update(revision=args.revision, inspection=digest(root / 'inspect.json'),
                      executable=executable, trigger=trigger, count=count)
        with (root / 'capture.json').open('x') as out:
            json.dump(inputs, out, indent=2)
    return dict(status='captured', runs=2)


def guest_state(path, end):
    """Compare mappings and every CPU slot. Verify but omit UUID and host provider clocks."""
    remaining = path.stat().st_size - 32
    require(32 < end < remaining <= 5 << 30, 'invalid guest image extent')
    with path.open('rb') as file:
        identity = file.read(32)
        entire, guest = sha256(identity), sha256()
        while file.tell() < remaining:
            block = file.read(min(1 << 20, remaining - file.tell()))
            require(block, 'truncated archive')
            entire.update(block)
            stop = end - file.tell() + len(block)
            if stop > 0:
                guest.update(block[:stop])
        require(file.read() == entire.digest(), 'archive checksum mismatch')
    return identity.hex(), guest.hexdigest()


def one(lines, prefix):
    matches = [line[len(prefix):] for line in lines if line.startswith(prefix)]
    require(len(matches) == 1, 'missing or duplicate ' + prefix.strip())
    return matches[0]


def fields(line):
    pairs = [token.split('=', 1) for token in line.split()]
    values = dict(pairs)
    require(len(pairs) == len(values), 'duplicate diagnostic field')
    return values


def observation(path, inputs):
    info = json.loads((path / 'stdout.log').read_bytes())
    require(info['executed'] is True and info['worker_create_errors'] == 0 and
            (inputs['package'] is None or info['source_unchanged'] is True),
            'unsuccessful replay stop')
    log = (path / 'stderr.log').read_text()
    lines = native_log(log)
    require('ARM_STATIC_OWNER admitted=1' in lines and
            not any(s.startswith(('ARM_OFFLINE ', 'checkpoint_load_ms=')) for s in lines),
            'expected fresh static execution')
    lines = lines[lines.index('ARM_STATIC_OWNER admitted=1') + 1:]
    summary = {k: uint(v) for k, v in fields(one(lines, 'ARM_CHECKED_SUMMARY ')).items()}
    require(summary['owners'] and summary['native_charges'], 'missing static execution')
    if inputs['trigger'] == 'packet':
        require(inputs['package'] and inputs['count'] == 1 and
                info['reason'] == 'scoped_submission_pending_execution' and
                info['capture_file'] == 'saved' and info['retired_submissions'] == 0,
                'expected first packet before execution')
        check_backend(['CPU_BACKEND native-arm64', *lines], 'native-arm64')
        data = gpu.read_file(path / 'submission.ps5s', gpu.MAX_BYTES)
        packet, *_ = gpu.decode(data)
        sequence = 1 + (info['suspend_points'] if info['guest_queue'] == 0 else 0)
        require(packet['origin'] == 2 and packet['queue'] == info['guest_queue'] + 1 and
                packet['sequence'] == sequence and packet['words'] == info['command_words'] > 0,
                'inconsistent submission')
        return None, dict(admitted=True, packet=packet, submissions=0)
    require(info['reason'] == 'checkpoint_saved', 'unsuccessful checkpoint stop')
    modules = fingerprint(one(log.splitlines(), 'checkpoint_inputs_sha256='))
    saved = fields('ms=' + one(lines, 'checkpoint_save_ms='))
    trace = fields('events=' + one(lines, 'checkpoint_observed='))
    calls, events, submissions = uint(saved['calls']), uint(saved['events']), uint(trace['submissions'])
    sequence, commands = fingerprint(trace['sequence_sha256']), fingerprint(trace['commands_sha256'])
    empty = sha256().hexdigest()
    require(events == uint(trace['events']) > 0 and sequence != empty and
            calls == info['service_count'] > 0 and submissions == info['retired_submissions'],
            'incomplete service or submission history')
    if inputs['trigger'] == 'calls':
        require(calls == inputs['count'] and not submissions and commands == empty and
                info['graphics_submission'] == 'not_reached', 'expected a pre-graphics checkpoint')
    else:
        require(inputs['trigger'] == 'submission' and submissions == inputs['count'] and
                commands != empty and info['command_words'] > 0, 'missing submission evidence')

    # FEX_FRAME.total includes helpers, service traps and reference work.
    # Checked attempts and reference calls can both retire zero instructions.
    live = ['CPU_BACKEND native-arm64', *lines]
    arm = coverage(live)
    require(arm['status'] != 'unverified' and arm['sequence'] == submissions and
            arm['owner_runs'] and arm['precompiled'] and not arm['rejected'], 'invalid CPU coverage')
    stats = check_backend(live, 'native-arm64')
    frame = tuple(map(uint, one(lines, 'FEX_FRAME ').split()))
    owner = tuple(map(uint, one(lines, 'ARM_OWNER ').split()))
    require((summary['native_charges'], summary['checked_retired'], summary['owners'], summary['requests']) ==
            (arm['precompiled'], arm['fex'], arm['owner_runs'], owner[3]) and
            stats['native_instructions'] == frame[2] and stats['native_calls'] == frame[3],
            'inconsistent owner counters')
    reference = uint(one(lines, 'checkpoint_arm_admitted=1 fex_reference_paths='))
    require('fallback_reasons' in stats and reference == stats['fallback_calls'] == frame[19] and
            stats['fallback_instructions'] == arm['total'] - frame[2] - sum(frame[21:24]),
            'inconsistent reference fallback')
    identity, state = guest_state(path / 'guest.ps5state', uint(one(lines, 'checkpoint_cpu_end=')))
    record = dict(modules=modules, total_charges=arm['total'], guest_state=state, service_count=calls,
                  events=events, service_sequence=sequence, submissions=submissions, commands=commands,
                  terminal=info, admitted=True, native_charges=arm['precompiled'], checked_retired=arm['fex'],
                  missing=summary['missing'], refusals=summary['refusals'], reference_calls=reference,
                  reference_charges=stats['fallback_instructions'])
    return identity, record


def read_pair(root):
    require(not root.is_symlink() and root.stat().st_uid == os.getuid() and
            not root.stat().st_mode & 0o077, 'expected a private capture directory')
    inputs = json.loads((root / 'capture.json').read_bytes())
    inspect = root / 'inspect.json'
    require(digest(inspect) == inputs['inspection'] and
            selection(inspect) == inputs['executable'] and
            re.fullmatch(r'[a-f0-9]{40}(?:[a-f0-9]{24})?', inputs['revision']) and
            type(inputs['count']) is int and 0 < inputs['count'] < 2**64, 'invalid capture identity')
    fingerprint(inputs['worker'])
    fingerprint(inputs['stimulus'])
    if inputs['package'] is not None:
        fingerprint(inputs['package'])
    first, second = root / '1', root / '2'
    packet = inputs['trigger'] == 'packet'
    require(inputs['runs'] == [evidence(first, packet), evidence(second, packet)] and
            inputs['runs'][0]['stderr'] != inputs['runs'][1]['stderr'], 'changed or duplicate run')
    identity, left = observation(first, inputs)
    repeat, right = observation(second, inputs)
    require(identity == repeat, 'changed checkpoint identity')
    for key in left:
        require(left[key] == right[key], 'irreproducible ' + key)
    return dict(schema=1, inputs=inputs, observation=left)


def report(pair, status):
    record = pair['observation']
    if 'packet' in record:
        return dict(status=status, runs=2, packet_words=record['packet']['words'], submissions=0)
    return dict(status=status, runs=2, **{key: record[key] for key in (
        'total_charges', 'native_charges', 'checked_retired', 'missing', 'refusals', 'reference_calls',
        'reference_charges', 'service_count', 'submissions')})


def freeze(args):
    pair = read_pair(args.control)
    with (args.control / 'frozen.json').open('x') as file:
        json.dump(pair, file, indent=2)
    return report(pair, 'frozen')


def verify(args):
    control = read_pair(args.control)
    require(control == json.loads((args.control / 'frozen.json').read_bytes()), 'changed frozen control')
    candidate = read_pair(args.candidate)
    require(len({r['stderr'] for p in (control, candidate) for r in p['inputs']['runs']}) == 4,
            'reused observation')
    for key in ('package', 'executable', 'inspection', 'stimulus', 'trigger', 'count'):
        require(control['inputs'][key] == candidate['inputs'][key], 'unmatched ' + key)
    for key, value in control['observation'].items():
        if value != candidate['observation'][key]:
            return dict(status='mismatch', field=key)
    return report(candidate, 'matched')


def main(argv=None):
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(required=True)
    record = modes.add_parser('capture', help='run one signed worker twice under the benchmark lock')
    record.set_defaults(action=capture)
    for flag in ('worker', 'source', 'output', 'ps5run'):
        record.add_argument('--' + flag, type=Path, required=True)
    record.add_argument('--stimulus', type=Path, help='private input shared by checkpoint runs')
    record.add_argument('--revision', required=True)
    record.add_argument('--wait', type=float, default=0, help='maximum lock wait in seconds')
    trigger = record.add_mutually_exclusive_group(required=True)
    trigger.add_argument('--calls', type=int, help='stop before any submissions')
    trigger.add_argument('--submissions', type=int, help='require this many retired command buffers')
    trigger.add_argument('--first-packet', action='store_true', help='compare a packaged input at submission entry')
    baseline = modes.add_parser('freeze', help='require two reproducible runs before pinning a control')
    baseline.add_argument('control', type=Path)
    baseline.set_defaults(action=freeze)
    check = modes.add_parser('verify', help='compare a fresh pair to the pinned control')
    check.add_argument('control', type=Path)
    check.add_argument('candidate', type=Path)
    check.set_defaults(action=verify)
    args = parser.parse_args(argv)
    try:
        result = args.action(args)
        print(json.dumps(result, sort_keys=True))
    except (OSError, ValueError, KeyError, TypeError, AttributeError, subprocess.SubprocessError) as exc:
        reason = str(exc) if isinstance(exc, Inconclusive) else 'invalid or incomplete capture'
        print(json.dumps(dict(status='inconclusive', reason=reason)), file=sys.stderr)
        return 2
    return int(result['status'] == 'mismatch')


if __name__ == '__main__':
    sys.exit(main())
