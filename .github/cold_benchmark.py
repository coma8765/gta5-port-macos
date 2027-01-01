"""One locked, owner-only static ARM64 preparation. Print only aggregate evidence."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from static_benchmark import ROOT, bench, check, preparation
import arm_prebuild as prebuild
import cold_audit
import cold_commands
import cold_host
import cold_stages


def save(path, data):
    temporary = path.with_suffix('.partial')
    with open(temporary, 'x', opener=lambda p, f: os.open(p, f, 0o600)) as stream:
        json.dump(data, stream, allow_nan=False, sort_keys=True)
        stream.flush()
        os.fsync(stream.fileno())
    temporary.rename(path)


def snapshot(source):
    """Include the entire package or directory, not just its main executable."""
    paths = source.rglob('*') if source.is_dir() else [source]
    result = {}
    for path in paths:
        check(not path.is_symlink())
        if path.is_dir():
            continue
        check(path.is_file())
        info = path.stat()
        result[str(path.relative_to(source))] = dict(sha256=prebuild.digest(path),
            size=info.st_size, device=info.st_dev, inode=info.st_ino,
            mtime_ns=info.st_mtime_ns, ctime_ns=info.st_ctime_ns)
    check(result)
    return result


def freeze(profile, source, build, generic):
    import capstone

    def git(*args):
        return subprocess.check_output(['/usr/bin/git', *args], cwd=ROOT, stderr=subprocess.DEVNULL)

    sdk = Path(cold_commands.tool('--sdk', 'macosx', '--show-sdk-path')).resolve()
    tools = [Path(sys.executable), Path(prebuild.CODESIGN), sdk / 'SDKSettings.json',
             sdk / 'usr/lib/libz.tbd', *(Path(cold_commands.tool('--find', t)) for t in ('clang++', 'ld'))]
    package = Path(capstone.__file__).parent
    tools += [p for p in package.rglob('*') if p.suffix in ('.py', '.dylib')]
    # Include uncommitted generator modules too. Ignored artifacts and the
    # private evidence tree never become Git inputs.
    sources = [p for directory in ('tools', 'src/cpu', 'include', '.github')
               for p in (ROOT / directory).rglob('*') if p.suffix in ('.py', '.hpp', '.h', '.cpp')]
    return dict(profile=profile, source=str(source), inputs=snapshot(source),
                revision=git('rev-parse', 'HEAD').decode().strip(),
                patch=hashlib.sha256(git('diff', '--no-ext-diff', '--binary', 'HEAD')).hexdigest(),
                compiler={str(p): prebuild.digest(p) for p in sources},
                build=str(build), generic={str(p): dict(path=str(dest), sha256=prebuild.digest(p))
                                           for p, dest in generic.items()},
                archives={str(p): cold_commands.members(p) for p in generic if p.suffix == '.a'},
                sdk=str(sdk), python=sys.version, toolchain={str(p): prebuild.digest(p) for p in tools},
                hardware=cold_host.hardware(), policy=cold_host.POLICY)


def stage(original, build, generic, frozen):
    build.mkdir(mode=0o700)
    for path, relative in generic.items():
        check(not relative.is_absolute() and '..' not in relative.parts)
        dest = build / relative
        dest.parent.mkdir(parents=True, exist_ok=True)
        check(not dest.exists())
        shutil.copy(path, dest)
        check(prebuild.digest(dest) == frozen['generic'][str(path)]['sha256'])
    recipe = cold_commands.relocate(original, build)
    check(not (build / '.arm-static').exists())
    return prebuild.fingerprint(build, recipe), {str(rel): prebuild.digest(build / rel)
                                                for rel in generic.values()}


def environment(root):
    import capstone

    tmp = root / 'tmp'
    tmp.mkdir(mode=0o700)
    # Never inherit compiler overrides, injected libraries, profiles, search
    # paths, launch hooks, or any previous user/compiler cache directory.
    return dict(PATH='/usr/bin:/bin', LC_ALL='C', HOME=str(tmp), TMPDIR=str(tmp),
                PYTHONPATH=str(Path(capstone.__file__).resolve().parents[1]),
                CCACHE_DISABLE='1', CLANG_MODULE_CACHE_PATH=str(tmp / 'modules'),
                PS5_EXPERIMENT_ARM_STATIC='1')


def invoke(command, build, env, lease):
    return subprocess.run(command, cwd=build, env=env, pass_fds=(lease.fileno(),),
                          stdin=subprocess.DEVNULL, capture_output=True, text=True, check=True)


def prepare(build, source, env, lease, phase):
    return invoke([sys.executable, '-B', '-S', ROOT / 'tools/arm_prebuild.py', '--build-dir', build,
                   '--source', source, '--audit', phase], build, env, lease)


def measure(build, source, env, lease, report):
    inspect = [build / 'ps5run', 'inspect', source, '--json']
    with cold_host.monitor() as host:
        report['host'] = host
        start = time.monotonic_ns()
        selection = json.loads(invoke(inspect, build, env, lease).stdout)
        selected = selection['executable_sha256']
        check(selection['track'] == 'inspect' and selection['status'] == 'pass'
              and selection['executed'] is False and re.fullmatch('[0-9a-f]{64}', selected))
        env['PS5_SELECTED_EXECUTABLE_SHA256'] = selected
        cold = prepare(build, source, env, lease, 'cold')
        stop = time.monotonic_ns()
        report['outer_ns'] = stop - start
    report['helper'] = preparation(cold.stderr, False)
    check(report['helper']['total_ms'] <= report['outer_ns'] / 1e6)
    receipt = json.loads((build / 'cold.json').read_bytes())
    line, = [s for s in cold.stderr.splitlines() if s.startswith('ARM_PREBUILD ')]
    helper = json.loads(line.partition(' ')[2])
    images = [json.loads(s.partition(' ')[2]) for s in cold.stderr.splitlines()
              if s.startswith('ARM_STATIC ')]
    check(len(images) == 1 + helper.get('library_images', 0))
    keys = ('decoded', 'lowered', 'capped', 'invalid', 'skipped', 'unsupported')
    report['inventory'] = {k: sum(im[k] for im in images) for k in keys}
    report['production'] = dict(receipt['production'], **{k: helper[k] for k in (
        'discovery_ms', 'generation_ms', 'owner_ms', 'compile_cpu_limit', 'compile_workers',
        'compile_budget_mib')})
    report.update(cold_stages.reconcile(start, stop, receipt['events']))
    save(build.parent / 'clock.json', dict(start_ns=start, stop_ns=stop, selected=selected))
    return cold.stdout, receipt


def trial(folder, profile, source, original, lease, report):
    report['stage'] = 'freeze'
    generic = cold_commands.generic_inputs(original)
    frozen = freeze(profile, source, original, generic)
    baseline = folder.parent / 'freeze.json'
    if not baseline.exists():
        save(baseline, frozen)
    prebuild.private(baseline, directory=False)
    check(frozen == json.loads(baseline.read_bytes()))
    report['revision'] = frozen['revision']
    build = folder / 'build'
    identity, staged = stage(original, build, generic, frozen)
    env = dict(environment(folder), PS5_COLD_IDENTITY=identity, SDKROOT=frozen['sdk'],
               PS5_COLD_LEASE=str(lease.fileno()))
    save(folder / 'generic.json', dict(identity=identity, files=staged, freeze=prebuild.digest(baseline)))
    report['stage'] = 'inspect_and_prepare'
    stdout, receipt = measure(build, source, env, lease, report)
    report['stage'] = 'cold_verification'
    check(snapshot(source) == frozen['inputs'])
    check(all(prebuild.digest(build / rel) == sha for rel, sha in staged.items()))
    key = cold_audit.expected_key(build, source, env, lease, identity, receipt)
    signed = receipt['signed_sha256']
    worker = cold_audit.verify(build, key, stdout, signed)
    save(folder / 'worker.json', worker)
    report['stage'] = 'warm_verification'
    warm = prepare(build, source, env, lease, 'warm')
    report['warm'] = preparation(warm.stderr, True)
    witness = json.loads((build / 'warm.json').read_bytes())
    check(witness['signed_sha256'] is None and
          witness['inputs'] == {k: v for k, v in receipt['inputs'].items() if v['origin'] == 'extract'})
    check(cold_audit.verify(build, key, warm.stdout, signed) == worker)
    report['stage'] = 'unchanged'
    check(identity == prebuild.fingerprint(build, prebuild.recipe(build)))
    check(freeze(profile, source, original, generic) == frozen)


def passes(profile, elapsed):
    check(type(elapsed) is int and elapsed > 0)
    return elapsed < 90_000_000_000 if profile == 'pathless' else elapsed <= 40_000_000_000


def consecutive(root, number, profile):
    # Recompute the streak from immutable attempts. Never trust a reported
    # count or carry a streak across a replaced freeze.
    freeze_id = prebuild.digest(root / 'freeze.json')
    count = 0
    for i in range(number, 0, -1):
        folder = root / f'{i:06d}'
        if i != number:
            result = folder / 'result.json'
            if not result.exists():
                break
            last = json.loads(result.read_bytes())
            if (last['status'] != 'passed' or last['profile'] != profile
                    or not passes(profile, last['outer_ns'])):
                break
        if json.loads((folder / 'generic.json').read_bytes())['freeze'] != freeze_id:
            break
        count += 1
    check(count > 0)
    return count


def attempt(root, profile, source, build):
    root.mkdir(mode=0o700, exist_ok=True)
    prebuild.private(root)
    # mkdir reserves a permanent ledger entry even on SIGKILL. A missing
    # result is an abort, so a later invocation cannot skip a failed trial.
    number = 1
    while True:
        folder = root / f'{number:06d}'
        try:
            folder.mkdir(mode=0o700)
            break
        except FileExistsError:
            prebuild.private(folder)
            number += 1
    save(folder / 'started.json', dict(profile=profile, utc_ns=time.time_ns(), policy=cold_host.POLICY))
    report = dict(attempt=number, profile=profile, status='aborted', consecutive=0, stage='lock')
    try:
        with bench.host_lock() as lease:
            trial(folder, profile, source, build, lease, report)
            report['stage'] = 'qualification'
            report['status'] = 'over_limit'
            if passes(profile, report['outer_ns']):
                count = consecutive(root, number, profile)
                report.update(status='passed', consecutive=count)
            report['stage'] = 'complete'
    except cold_host.Contaminated as exc:
        report.update(status='contaminated', host=exc.report)
    except SystemExit as exc:
        if exc.code != bench.BUSY:
            raise
        report['status'] = 'busy'
    except KeyboardInterrupt:
        report['status'] = 'aborted'
    except Exception:
        # Do not expose raw paths, commands, child output or private hashes.
        report['status'] = 'invalid'
    finally:
        report['series_complete'] = report['consecutive'] >= (3 if profile == 'pathless' else 1)
        save(folder / 'result.json', report)
    return report


def main():
    os.umask(0o077)
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--profile', required=True, choices=('animal-well', 'pathless'))
    cli.add_argument('--source', required=True, type=Path)
    cli.add_argument('--build-dir', required=True, type=Path)
    cli.add_argument('--evidence', required=True, type=Path)
    args = cli.parse_args()
    try:
        source = args.source.resolve()
        root = args.evidence.resolve()
        check(not root.is_relative_to(ROOT) and not root.is_relative_to(source))
        build = args.build_dir.resolve()
        check(not root.is_relative_to(build))
        report = attempt(root, args.profile, source, build)
        print(json.dumps(report, allow_nan=False))
        return bench.BUSY if report['status'] == 'busy' else int(report['status'] != 'passed')
    except Exception:
        print('Cannot record private benchmark attempt', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
