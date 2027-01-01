"""Compare two trusted, completed private cold attempts. Emit aggregates only."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import statistics
import struct
import subprocess
import tempfile
import threading
import time

import cold_benchmark as cold
from static_benchmark import FLIPS, check, metrics
import linked_program
import reference_replay as replay
import skip_draw


def descriptor_link(rows, link, stage, build):
    # The serialized receipt is sorted by name, and parallel compiler launches
    # do not preserve link order. Check the entire object inventory in place.
    worker = stage / 'ps5_live'
    inventory = {str(stage / name) for name in rows if name.endswith('.o')}
    check(all(row['origin'] == 'assemble' for name, row in rows.items() if Path(name).name == 'resume_data.o'))
    start = link.index(str(stage / 'program.o'))
    objects = link[start:start + len(inventory)]
    check(set(objects) == inventory and objects[1] == str(stage / 'spans.o')
          and objects[-1] == str(stage / 'entries.o'))
    check(all(link.count(obj) == 1 for obj in inventory))
    # Replay the audit's exact recipe, including any inventory-dependent
    # protections after the final object. Never classify options as objects.
    if build is not None:
        path = build / cold.cold_commands.LINK
        generic = json.loads((build.parent / 'generic.json').read_bytes())
        raw = path.read_bytes()
        check(hashlib.sha256(raw).hexdigest() == generic['files'][str(cold.cold_commands.LINK)])
        recipe = shlex.split(raw.decode())
    else:
        # Standalone receipts only expose the generated part of the recipe.
        output = link.index('-o')
        check(not any('-segprot' in arg for arg in link[:start] + link[output+2:]))
        recipe = ['-o', 'ps5_live']
        link = link[start:output+2]
    cold.cold_commands.check_link((None, recipe, None), link, list(map(Path, objects)), worker)


def producers(result, receipt, warm, *, build=None):
    rows = receipt['inputs']
    extracted = {k: v for k, v in rows.items() if v['origin'] == 'extract'}
    check(result['helper']['cache_hit'] is False and result['warm']['cache_hit'] is True
          and all(result['warm'][k + '_ms'] == 0 for k in ('emit', 'compile', 'link', 'sign'))
          and extracted and warm['inputs'] == extracted and warm['signed_sha256'] is None)
    check(len(warm['commands']) == 2 and Path(warm['commands'][0][0]).name == 'ps5_native_text'
          and warm['commands'][1][:-1] == [cold.prebuild.CODESIGN, '--verify', '--strict'])
    # Only the owner and metadata are allowed to change. Compare every
    # independently compiled executable unit and all resume data.
    common = {k: v for k, v in rows.items() if Path(k).name not in (
        'program.hpp', 'program.o', 'spans.inc', 'entries.inc', 'entries.o', 'spans.o',
        'spans.bin', 'span_data.s', 'span_data.o', 'ps5_live')}
    check(rows['program.o']['origin'] == 'compile' and rows['ps5_live']['origin'] == 'link')
    # Recovered files cannot satisfy a cold attempt. Each object must
    # have a fresh producer, including both directly generated tables.
    outputs = [Path(cmd[cmd.index('-o') + 1]) for cmd in receipt['commands'] if '-o' in cmd]
    stage, = {path.parent for path in outputs if path.name == 'ps5_live'}
    produced = [str(path.relative_to(stage)) for path in outputs]
    check(len(produced) == len(set(produced)) and set(produced) == {
        k for k, row in rows.items() if row['origin'] in ('link', 'compile', 'assemble')})
    check(all([arg for arg in cmd if arg.startswith('-O')] == ['-O3'] and '--no-default-config' in cmd
              for cmd in receipt['commands'] if '-o' in cmd))
    direct = [name for name in ('spans.o', 'entries.o') if name in rows]
    check(all(rows[k]['origin'] == 'generate' for k in direct))
    check(all(row['origin'] in ('compile', 'assemble') for k, row in rows.items()
              if k.endswith('.o') and k not in direct))
    if 'spans.o' in direct:
        link, = [cmd for cmd in receipt['commands'] if '-o' in cmd and
                 cmd[cmd.index('-o') + 1] == str(stage / 'ps5_live')]
        check(direct == ['spans.o', 'entries.o'] and not any(k.endswith('spans.inc') for k in rows))
        descriptor_link(rows, link, stage, build)
    return common


def common_build(freeze, production, commands):
    # The frozen paths are absolute and necessarily differ across checkouts.
    # Limit exceptions to the metadata generators and their auditors.
    root, = [Path(p).parents[1] for p in freeze['compiler'] if p.endswith('/tools/arm_prebuild.py')]
    sources = {str(Path(p).relative_to(root)): digest for p, digest in freeze['compiler'].items()}
    for name in ('arm_entries', 'arm_native', 'arm_object', 'arm_prebuild', 'arm_spans', 'cold_audit', 'cold_commands',
                 'linked_program', 'reference_static', 'test_arm_reference_static', 'test_cold_audit', 'test_cold_commands'):
        sources.pop('tools/' + name + '.py', None)
    for name in ('signed_workers', 'test_cold_benchmark'):
        sources.pop('.github/' + name + '.py', None)
    deps = {row['path']: row['sha256'] for row in freeze['generic'].values() if row['path'].startswith('deps/')}
    check('src/cpu/arm_native.cpp' in sources and 'tools/arm_resume.py' in sources
          and {'deps/fex/lib/libFEXCore.a', 'deps/unicorn/lib/libunicorn.a'} <= deps.keys())
    steps = []
    for cmd in commands:
        for arg in cmd:
            if arg.startswith('-fconstexpr-steps='):
                check('-o' in cmd and Path(cmd[cmd.index('-o') + 1]).name == 'program.o')
                steps.append(arg)
    return dict(sources=sources, deps=deps, jobs=production['compile_cpu_limit'], steps=steps)


def audit(folder):
    def read(name):
        return json.loads((folder / name).read_bytes())

    cold.prebuild.private(folder)
    result = read('result.json')
    freeze = read('../freeze.json')
    check(result['stage'] == 'complete' and result['status'] in ('passed', 'over_limit')
          and result['host']['contamination'] == [] and result['host']['samples'] > 0
          and result['revision'] == freeze['revision'] and result['profile'] == freeze['profile']
          and read('generic.json')['freeze'] == cold.prebuild.digest(folder.parent / 'freeze.json'))
    clock = read('clock.json')
    check(clock['stop_ns'] - clock['start_ns'] == result['outer_ns'] == sum(result['stages_ns'].values()))
    receipt, warm = read('build/cold.json'), read('build/warm.json')
    common = producers(result, receipt, warm, build=folder / 'build')
    rows = receipt['inputs']
    counts = result['inventory']
    check(counts['decoded'] >= counts['lowered'] > 0 and
          not any(counts[k] for k in ('invalid', 'skipped', 'capped', 'unsupported')))
    worker = read('worker.json')
    check(warm['commands'][1][-1] == worker['path'])
    check(worker == cold.cold_audit.verify(folder / 'build', worker['key'], worker['path'] + '\n',
                                            receipt['signed_sha256']))
    build = common_build(freeze, result['production'], receipt['commands'])
    # The descriptor-only comparison also requires identical entry and payload objects.
    payloads = {k: v for k, v in rows.items() if Path(k).name in
                ('entries.o', 'spans.bin', 'span_data.s', 'span_data.o')}
    return dict(worker=worker, revision=freeze['revision'], linked='entries.o' in rows,
                descriptors='spans.o' in rows, payloads=payloads, steps=build.pop('steps'),
                evidence=dict(selected=clock['selected'], inventory=counts, common=common,
                              build=build,
                              **{k: freeze[k] for k in ('inputs', 'hardware', 'toolchain', 'sdk',
                                                        'python', 'policy', 'profile')}))


def ready(control, candidate, source):
    a, b = audit(control), audit(candidate)
    check(a['evidence']['profile'] in ('animal-well', 'pathless'))
    check(not a['descriptors'] and b['linked'] and a['linked'] == b['descriptors']
          and a['revision'] != b['revision'] and a['worker']['inode'] != b['worker']['inode']
          and a['evidence'] == b['evidence'])
    if b['descriptors']:
        check(not b['steps'] and a['payloads'] == b['payloads'])
    else:
        check(a['steps'] == b['steps'])
    evidence = a['evidence']
    check(cold.snapshot(source) == evidence['inputs'])
    workers = [Path(side['worker']['path']) for side in (a, b)]
    counts = linked_program.compare(*workers, linked_spans=b['descriptors'])
    if b['descriptors']:
        # Only the pre-#1651 owner used the finite #1642 evaluation budget.
        budget = min(32 * counts['spans'], (1 << 32) - 1)
        check(a['steps'] == ([f'-fconstexpr-steps={budget}'] if budget > 1 << 20 else []))
    check(counts['entries'] == evidence['inventory']['lowered'])
    counts['checked'] = evidence['inventory']['decoded'] - counts['entries']
    return workers, evidence, counts


def draw(info, log):
    check(skip_draw.completed(info, FLIPS) and info['source_unchanged'] is True)
    coverage = skip_draw.require_native(log, FLIPS)
    rows = skip_draw.intervals(log, FLIPS)
    times = metrics([row[1] for row in rows], 10)
    compiled = [tuple(map(replay.uint, line.split()[1:])) for line in replay.native_log(log)
                if line.startswith('FEX_COMPILE ')]
    check([row[0] for row in compiled] == list(range(1, FLIPS + 1)))
    check(all(len(row) == 5 for row in compiled))
    check(coverage['precompiled_pct'] >= 98)
    return dict(runtime_blocks=compiled[-1][1], median_ms=times['median'], p95_ms=times['p95'],
                precompiled_pct=coverage['precompiled_pct'], checked=coverage['fex'])


def timed_draw(command, env, lease):
    # Skipped flips emit SCOPED_CPU but never call the surface timer.
    first = None
    with tempfile.TemporaryFile() as out, subprocess.Popen(
            command, env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.PIPE,
            pass_fds=(lease.fileno(),)) as proc:
        timer = threading.Timer(1950, proc.kill)
        timer.start()
        try:
            log = []
            for line in proc.stderr:
                log.append(line)
                if line.startswith(b'CPU_BACKEND '):
                    first = None
                if first is None and line.startswith(b'SCOPED_CPU ') and json.loads(line[11:])['kind'] == 'skipped':
                    first = (time.monotonic_ns() - int(env['PS5_ARM_EXEC_NS'])) / 1e6
            check(proc.wait() == 0 and first is not None)
        finally:
            timer.cancel()
            if proc.poll() is None:
                proc.kill()
        out.seek(0)
        return subprocess.CompletedProcess(command, 0, out.read(), b''.join(log)), first


def launch(worker, source, selected, mode, seed, lease):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
    env.update(PS5_EXPERIMENT_ARM_STATIC='1', PS5_SELECTED_EXECUTABLE_SHA256=selected,
               PS5_FEX_TIMING='1', PS5_EXPERIMENT_SCOPED_CPU_TIMING='1')
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        if mode == 'packet':
            command = [worker, source, '--auto', '--capture-command-root', root / 'submission.ps5s']
        elif mode == 'calls':
            command = [worker, source, '--auto', '--native-checkpoint', '--stop-after-checkpoint',
                       '--checkpoint-save', root / 'guest.ps5state', '--checkpoint-after-calls', '4000000']
        else:
            command = skip_draw.command(worker, source, FLIPS, native=True)
        with cold.cold_host.monitor() as host:
            env['PS5_ARM_EXEC_NS'] = env['PS5_ARM_SELECTION_NS'] = str(time.monotonic_ns())
            if mode == 'draw':
                run, first = timed_draw(command, env, lease)
            else:
                run = subprocess.run(command, input=seed, capture_output=True, env=env,
                                     pass_fds=(lease.fileno(),), timeout=1950, check=True)
        log = run.stderr.decode(errors='replace')
        lines = replay.native_log(log)
        check('ARM_STATIC_OWNER admitted=1' in lines and not any(s.startswith('ARM_OFFLINE ') for s in lines))
        launch_rows = [json.loads(line[11:]) for line in log.splitlines() if line.startswith('ARM_LAUNCH ')]
        entry, admission = launch_rows[:2]
        check(entry['exec_ms'] > 0 and admission['entry_to_admission_ms'] >= admission['admission_ms'] > 0)
        aggregate = dict(entry_ms=entry['exec_ms'], admission_ms=admission['admission_ms'],
                         entry_to_admission_ms=admission['entry_to_admission_ms'],
                         load1=host['before']['load1'], background_cores=host['background_cores'],
                         swapin_bytes=host['swapin_bytes'], samples=host['samples'])
        hit = log.count('"qualification_cache"') == 1 and bool(
            re.search(r'^\s*"qualification_cache":\s*"hit"\s*,?$', log, re.M))
        if mode == 'draw':
            aggregate.update(draw(json.loads(run.stdout), log))
            aggregate['first_flip_ms'] = first
            check(aggregate['first_flip_ms'] > 0)
            return None, aggregate, hit
        (root / 'stdout.log').write_bytes(run.stdout)
        (root / 'stderr.log').write_bytes(run.stderr)
        inputs = dict(trigger=mode, count=1 if mode == 'packet' else 4_000_000, package=source.is_file() or None)
        _, record = replay.observation(root, inputs)
        if mode == 'calls':
            compile_row = replay.one(lines, 'FEX_COMPILE ').split()
            check(len(compile_row) == 5 and compile_row[0] == '0')
            aggregate['runtime_blocks'] = replay.uint(compile_row[1])
            summary, = [row for row in (json.loads(line[11:]) for line in lines if line.startswith('SCOPED_CPU '))
                        if row['kind'] == 'summary']
            check(summary['services'] == record['service_count'] and summary['engine_ns'] > 0)
            check(record['native_charges'] * 100 >= 98 * record['total_charges'])
            aggregate.update(engine_ms=summary['engine_ns'] / 1e6, events=record['events'],
                             native=record['native_charges'], checked=record['checked_retired'],
                             missing=record['missing'], refusals=record['refusals'])
        return record, aggregate, hit


def series(workers, source, evidence, lease, pairs):
    packet = evidence['profile'] == 'animal-well'
    seed = b'' if packet else os.urandom(8)
    expected = None
    results = []
    # Two independent first packets per worker. For checkpoint trials a
    # single qualification pair precedes the matching measured checkpoints.
    warmups = 2 if packet else 1
    for index in range(-warmups, pairs):
        mode = ('packet' if index < 0 else 'draw') if packet else 'calls'
        pair = [None, None]
        for side in ((1, 0) if index % 2 else (0, 1)):
            record, row, hit = launch(workers[side], source, evidence['selected'], mode, seed, lease)
            check(index < 0 or hit)
            if record is not None:
                if expected is None:
                    expected = record
                check(record == expected)
            pair[side] = row
        if index >= 0:
            check(pair[0]['runtime_blocks'] == pair[1]['runtime_blocks'])
            results.append(pair)
    check(cold.snapshot(source) == evidence['inputs'])
    fields = ('median_ms', 'p95_ms', 'first_flip_ms') if packet else ('engine_ms',)
    return dict(pairs=results, change_pct={
        k: 100 * (statistics.median(b[k] for a, b in results) /
                  statistics.median(a[k] for a, b in results) - 1) for k in fields})


def main():
    os.umask(0o077)
    cli = argparse.ArgumentParser(description=__doc__)
    for name in ('control', 'candidate', 'source'):
        cli.add_argument(name, type=Path)
    cli.add_argument('--pairs', type=int, default=0, help='omit for inventory only, otherwise at least three')
    cli.add_argument('--wait', type=float, default=0)
    args = cli.parse_args()
    try:
        check(args.pairs == 0 or args.pairs >= 3)
        with cold.bench.host_lock(wait=args.wait) as lease:
            source = args.source.resolve(strict=True)
            workers, evidence, counts = ready(args.control.resolve(), args.candidate.resolve(), source)
            print(json.dumps(dict(linked=counts)), flush=True)
            if args.pairs:
                result = series(workers, source, evidence, lease, args.pairs)
                for folder in (args.control, args.candidate):
                    audit(folder.resolve())
                print(json.dumps(result, allow_nan=False))
    except cold.cold_host.Contaminated as exc:
        cli.exit(2, json.dumps(dict(excluded=exc.report['contamination'])) + '\n')
    except (OSError, ValueError, KeyError, TypeError, IndexError, struct.error, subprocess.SubprocessError,
            cold.prebuild.Failure):
        cli.exit(2, 'incomplete or mismatched evidence\n')


if __name__ == '__main__':
    main()
