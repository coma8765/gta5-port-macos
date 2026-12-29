"""Evidence for ARM startup. The preflight never executes guest instructions."""
import json
import os
import re
from pathlib import Path
import subprocess
import time

from arm_host_time import numbers, reject_constant, require, union_ns, unique
from ssh_bench import digest, save


CASES = ('cold', 'warm', 'optimized')
LEGACY_HEADERS = ('PS5_ARM_NATIVE_HEADER', 'PS5_ARM_NATIVE_HEADERS', 'PS5_FEX_STATIC_HEADER')
HEADERS = (*LEGACY_HEADERS, 'PS5_ARM_WARM_HEADERS')
FIXTURES = ('PS5_ARM_NATIVE_FIXTURE', 'PS5_FEX_REGIONS_FIXTURE')
REASONS = {'cold': 'cold_compiler_unavailable', 'warm': 'warm_loader_unavailable'}


def decode(payload):
    obj = json.loads(payload, object_pairs_hook=unique, parse_constant=reject_constant)
    require(type(obj) is dict, 'expected JSON object')
    return obj


def build_inventory(build, case):
    """Check the selected build, independently of what the running executable reports."""
    cache, binary = build / 'CMakeCache.txt', build / 'ps5_live'
    require(binary.is_file() and os.access(binary, os.X_OK), 'missing live executable')
    settings = {}
    for line in cache.read_text().splitlines():
        if not line or line.startswith(('#', '//')):
            continue
        key, sep, value = line.partition('=')
        if sep:
            name = key.partition(':')[0]
            require(name not in settings, 'duplicate build setting')
            settings[name] = value
    require(settings.get('CMAKE_BUILD_TYPE') == 'Release' and settings.get('PS5_FEXCORE') == 'ON',
            'expected a checked Release build')
    require(all(key in settings for key in (*LEGACY_HEADERS, *FIXTURES, 'PS5_CPU_PROFILE_USE')),
            'incomplete build inventory')
    require(all(settings[k] == 'OFF' for k in FIXTURES), 'fixture build')
    require(not settings['PS5_FEX_STATIC_HEADER'], 'embedded static regions')
    # Older linked controls predate warm modules. Their headers remain
    # required. Warm native bindings are still compiled into the host.
    artifacts = [(key, path) for key in (*HEADERS, 'PS5_CPU_PROFILE_USE')
                 for path in settings.get(key, '').split(';') if path]
    if case == 'optimized':
        require(any(k in HEADERS for k, _ in artifacts), 'missing optimized program')
    else:
        require(not artifacts, 'prelinked program or profile')
        for key, flags in settings.items():
            if key.startswith('CMAKE_') and 'FLAGS' in key:
                require(not any(flag in flags for flag in ('-fprofile-use', '-fprofile-instr-use',
                            '-fprofile-sample-use', 'PS5_ARM_NATIVE_HEADER', 'PS5_FEX_STATIC_HEADER',
                            'PS5_ARM_WARM_')),
                        'unexpected compiler training input')
    # Record digests privately. Never publish title-specific paths, contents or hashes.
    files = [dict(kind=k, sha256=digest(Path(p))) for k, p in artifacts]
    for i in range(sum(k == 'PS5_ARM_WARM_HEADERS' for k, _ in artifacts)):
        payload = build / f'arm_modules-{i}.bin'
        require(payload.is_file() and not payload.is_symlink(), 'missing warm metadata')
        files.append(dict(kind='warm_metadata', sha256=digest(payload)))
    local = build / 'cpu-local.profdata'
    if settings.get('PS5_CPU_AUTO_PGO') == 'ON' and local.is_file():
        files.append(dict(kind='synthetic_pgo', sha256=digest(local)))
    return dict(binary=digest(binary), cmake=digest(cache), artifacts=files)


def inventory(root):
    require(root.is_dir() and not root.is_symlink(), 'expected a real directory')
    result = {}
    for path in root.rglob('*'):
        require(not path.is_symlink() and (path.is_file() or path.is_dir()), 'invalid cache entry')
        result[str(path.relative_to(root))] = digest(path) if path.is_file() else None
    return result


def inputs(directory, case, cache_root):
    for root in (directory / 'inputs', cache_root):
        require(root.is_dir() and not root.is_symlink(), 'invalid input or cache root')
    require(not any((directory / 'inputs').iterdir()), 'seeded training root')
    if case == 'cold':
        require(not any(cache_root.iterdir()), 'seeded cold cache')
        return {}
    cache = inventory(cache_root)
    require(any(cache.values()), 'missing warm artifacts')
    return cache


def marker(lines):
    rows = [line for line in lines if line.lstrip().startswith('ARM_STARTUP')]
    require(len(rows) == 1 and rows[0].startswith('ARM_STARTUP '), 'missing or duplicate startup evidence')
    return decode(rows[0].partition(' ')[2])


def validate_startup(row, case, retirements=()):
    """One monotonic clock domain. Reconcile reported blocking time against the union."""
    selected, drained, pending, training, cached = numbers(
        row, 'selection_ns', 'drain_ns', 'pending', 'training_reads', 'cache_reads')
    require(0 < selected <= drained and not pending, 'incomplete drain')
    require(row.get('prelinked') is (case == 'optimized'), 'unexpected linked program')
    require(not training and (case == 'warm' or not cached), 'unexpected runtime training or cache read')
    if row.get('status') == 'unsupported':
        require(case in REASONS and row.get('reason') == REASONS[case] and
                'image_ready_ns' in row and row['image_ready_ns'] is None and
                not cached and not retirements and
                not any(k in row for k in ('intervals', 'first_guest_ns', 'first_flip_ns', 'blocking_ns')),
                'inconsistent unsupported preflight')
        return dict(status='unsupported', reason=row['reason'], ready=False,
                    selection_to_drain_ns=drained-selected, startup_ns=None)
    require(row.get('status') == 'ready' and (case != 'warm' or cached), 'missing readiness or cache reuse')
    image, guest, flip, claimed = numbers(row, 'image_ready_ns', 'first_guest_ns', 'first_flip_ns', 'blocking_ns')
    require(selected <= image <= guest <= flip <= drained and retirements and retirements[0] == flip and
            all(type(t) is int and t <= drained for t in retirements) and
            all(a < b for a, b in zip(retirements, retirements[1:])), 'invalid startup milestones')
    stages = {'lookup', 'queue', 'codegen', 'publish'}
    seen, blocking, emitted = set(), [], set()
    intervals = row.get('intervals')
    require(type(intervals) is list, 'missing startup intervals')
    for interval in intervals:
        require(type(interval) is list and len(interval) == 4, 'invalid interval')
        kind, start, end, blocks = interval
        require(type(kind) is str and (kind in stages or kind == 'helper') and
                type(start) is int and type(end) is int and type(blocks) is bool and
                selected <= start <= end <= drained, 'invalid startup interval')
        if end <= flip:
            seen.add(kind)
        if image <= start < end <= guest:
            emitted.add(kind)
        if blocks:
            blocking.append((start, end))
    require(seen >= stages, 'missing startup stage')
    require(case != 'cold' or {'codegen', 'publish'} <= emitted, 'missing first-touch generation')
    initial = union_ns(blocking, selected, flip)
    require(initial == claimed, 'overlapping or omitted blocking time')
    later = [union_ns(blocking, a, b) for a, b in zip(retirements, retirements[1:])]
    return dict(status='measured', ready=True, startup_ns=initial, first_flip_ns=flip-selected,
                startup_under_70ms=initial < 70_000_000, stalls_over_16ms=sum(x > 16_000_000 for x in later),
                max_stall_ns=max(later, default=None), last_flip_to_drain_ns=drained-retirements[-1])


def verify_preflight(build, log, case, cache_root=None):
    directory = log.parent
    record = decode((directory / 'preflight.json').read_text())
    require(case in REASONS and record.get('case') == case and record.get('exit') == 1,
            'wrong preflight case or exit')
    require(record.get('build') == build_inventory(build, case) and record.get('stderr') == digest(log),
            'changed build or log')
    entries = inputs(directory, case, cache_root or directory / 'cache')
    require(record.get('cache') == entries, 'changed cache inventory')
    duration, = numbers(record, 'process_ns')
    lines = log.read_text().splitlines()
    require(not any(line.startswith(('CPU_BACKEND ', 'ARM_NATIVE ', 'RT_FRAME ', 'ARM_WARM '))
                    for line in lines), 'unexpected execution during preflight')
    result = validate_startup(marker(lines), case)
    require(result['status'] == 'unsupported' and duration >= result['selection_to_drain_ns'],
            'invalid preflight duration')
    return dict(result, case=case, process='fresh', process_ns=duration, cache_entries=len(entries),
                prelinked=False, training_reads=0, cache_reads=0)


def preflight(build, source, directory, case, cache_root=None):
    require(case in REASONS and source.exists(), 'invalid preflight input')
    build = build.resolve(strict=True)
    linked = build_inventory(build, case)
    directory.mkdir(mode=0o700)
    directory = directory.resolve()
    (directory / 'inputs').mkdir(mode=0o700)
    if cache_root is None:
        cache_root = directory / 'cache'
        cache_root.mkdir(mode=0o700)
    before = inputs(directory, case, cache_root)
    cache_root = cache_root.resolve()
    require(cache_root != directory / 'inputs', 'aliased training and cache roots')
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_', 'LLVM_'))}
    env.update(PS5_EXPERIMENT_ARM_COLD='1', PS5_ARM_COLD_CASE=case,
               PS5_ARM_INPUT_ROOT=str(directory / 'inputs'), PS5_ARM_CACHE_ROOT=str(cache_root))
    cmd = [build / 'ps5_live', source.resolve(strict=True), '--arm-cold-preflight']
    log = directory / 'stderr.log'
    with log.open('xb') as err, (directory / 'stdout.log').open('xb') as out:
        start = time.monotonic_ns()
        p = subprocess.run(cmd, cwd=directory, env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                           timeout=60)
        elapsed = time.monotonic_ns()-start
    save(directory / 'preflight.json', dict(case=case, process_ns=elapsed, exit=p.returncode,
                                          build=linked, cache=before, stderr=digest(log)))
    return verify_preflight(build, log, case, cache_root)


def control(build, log, reference, first, last, assess):
    """Re-analyze a pinned lag-one run. A linked control cannot certify cold readiness."""
    import statistics
    import arm_outer_clock
    import fex_compare
    import fex_bench

    run = log.parent
    require(log.name == 'stderr.log' and not run.samefile(reference), 'expected independent replay evidence')
    linked = build_inventory(build, 'optimized')
    proof = decode((run / 'build.json').read_text())
    headers = [f['sha256'] for f in linked['artifacts'] if f['kind'] in HEADERS]
    require(proof.get('binary') == linked['binary'] and [proof.get('header')] == headers,
            'control executable or header changed')
    expected = fex_compare.identity(reference)
    actual = fex_compare.identity(run)
    warm = any(f['kind'] == 'warm_metadata' for f in linked['artifacts'])
    options = decode((run / 'options.json').read_text())
    if warm:
        require(options.pop('PS5_EXPERIMENT_ARM_COLD', None) == '1', 'missing warm module opt-in')
    require(actual == expected and options == decode((reference / 'options.json').read_text()),
            'input, control, guest state or capture mismatch')
    inputs, terminal, frames, captures = actual
    load, skip, count, lag = numbers(inputs, 'load', 'skip', 'frames', 'frame_lag')
    require(first >= load + skip and last == load + skip + count - 1, 'unexpected gameplay window')
    require(lag == 1 and inputs.get('image') and inputs.get('shaders') and
            1 <= first <= last == len(frames) and terminal.get('executed') is True and
            terminal.get('source_unchanged') is True and terminal.get('reason') == 'live_frame_limit' and
            terminal.get('submissions_returned') == last, 'incomplete or invalid control session')
    lines = log.read_text().splitlines()
    module = None
    if warm:
        markers = [line for line in lines if line.lstrip().startswith('ARM_MODULE')]
        require(len(markers) == 1, 'missing or duplicate module evidence')
        hit = re.fullmatch(r'ARM_MODULE result=hit reason=ok lookup_ns=([0-9]+) validation_ns=([0-9]+) '
                           r'relocation_ns=([0-9]+) publication_ns=([0-9]+) fixed=1 services=1', markers[0])
        require(hit, 'warm module unavailable or unsupported')
        module = dict(zip(('lookup_ns', 'validation_ns', 'relocation_ns', 'publication_ns'),
                          map(int, hit.groups())))
    records = fex_bench.frames(log)
    fex_bench.check_lag(records, 1)
    require(all(f['nonblack_pixels'] > 0 for f in records[first-1:]), 'empty gameplay frame')
    upper = any(line.startswith('ARM_UPPER ') for line in lines)
    timing = arm_outer_clock.measure(lines, first, last, rows=True, upper_only=upper)
    counters = assess(lines, first, last)
    require('window' in counters and counters['window']['generated_charges'] > 0,
            'missing generated execution evidence')

    def metric(key, limit):
        values = sorted(row[key] for row in timing['rows'])
        return dict(mean_ms=statistics.mean(values)/1e6, median_ms=statistics.median(values)/1e6,
                    p95_ms=values[(95*len(values)-1)//100]/1e6, max_ms=values[-1]/1e6,
                    violations=sum(x > limit for x in values))

    explicit = any(line.lstrip().startswith('ARM_STARTUP') for line in lines)
    startup = validate_startup(marker(lines), 'optimized', [r['retire_ns'] for r in records]) if explicit else None
    return dict(case='optimized', status='control', cold_ready=False, prelinked=True,
                input_artifacts=len(linked['artifacts']), captures=len(captures), frame_lag=1,
                first=first, last=last, frames=last-first+1, startup=startup,
                module=module, linked_preparation_ns=counters['compilation']['initial_ns'],
                diagnostic_only=True, cpu_upper=metric('cpu_upper_ns', 10_000_000),
                adjusted_host=metric('host_ns', 16_000_000),
                dispatch={k: counters[k] for k in ('first_return', 'window', 'all_frames')},
                validations_per_access=None, mapping_cpu_pct=None)
