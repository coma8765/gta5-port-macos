"""Exercise rotation and measure worker launch through the same generated stop."""
import json
from pathlib import Path
import re
import sys
import tempfile
from time import perf_counter_ns

from native_checkpoint import run


def prepare(build, guest, iterations):
    run([build / 'scoped_validation_fixture', guest, str(iterations), guest.name], 0)
    script = Path(__file__).resolve().parents[2] / 'tools/arm_prebuild.py'
    worker = run([sys.executable, '-B', script, '--build-dir', build, '--source', guest], 0)
    run(['/usr/bin/codesign', '--verify', '--strict', worker.stdout.strip()], 0)
    return [worker.stdout.strip(), guest, '--auto', '--validate-runtime']


def rotate(directory, interval=4, count=2, budget=1 << 30):
    return ['--native-checkpoint', '--checkpoint-dir', directory, '--checkpoint-every-calls',
            str(interval), '--checkpoint-keep', str(count), '--checkpoint-keep-bytes', str(budget)]


def launch(command, *args, reason='unresolved_call'):
    start = perf_counter_ns()
    p = run([*command, *args], 1, PS5_EXPERIMENT_ARM_STATIC='1')
    elapsed = (perf_counter_ns() - start) / 1e6
    info = json.loads(p.stdout)
    assert info['reason'] == reason, (info, p.stderr[-1200:])
    if reason != 'unresolved_call':
        assert 'checkpoint_save_ms=' not in p.stderr
        return info['service_count']
    assert 'CPU_BACKEND native-arm64' in p.stderr
    if args:
        assert 'checkpoint_arm_admitted=1' in p.stderr
    validation, = [json.loads(line) for line in p.stderr.splitlines()
                   if line.startswith('{"type":"runtime_validation"')]
    rows = [dict(field.split('=') for field in line.split()) for line in p.stderr.splitlines()
            if line.startswith('checkpoint_rotation=')]
    print(json.dumps(dict(wall_ms=elapsed, calls=info['service_count'], attempts=rows,
                          transfers=re.findall(r'checkpoint_(?:save|load)_ms=.*', p.stderr))), flush=True)
    keys = ('nid', 'guest_pc', 'trap_pc', 'return_pc', 'service_count', 'retired_submissions',
            'retired_releases', 'workers_started', 'workers_exited', 'worker_calls', 'command_words',
            'shader_calls', 'mapped_bytes')
    return {k: info[k] for k in keys}, validation, rows, p.stderr


def main(build, root):
    command = prepare(build, root / 'graphics-split', 2)
    directory = root / 'rotation'
    flags = rotate(directory)
    for bad in (flags[:-2], flags[1:], flags + flags[1:3], rotate(directory, 3),
                rotate(directory, count=65), rotate(directory, budget=0),
                rotate(directory, budget=1 << 64), flags + ['--checkpoint-observe-from', '1'],
                flags + ['--checkpoint-save', root / 'conflict', '--checkpoint-after-init'],
                flags + ['--stop-after-checkpoint'], flags + ['--menu-probe-flips', '1,2,3']):
        run([*command, *bad], 2, PS5_EXPERIMENT_ARM_STATIC='1')
        assert not directory.exists()
    launch(command)  # Warm the normal CPU qualification cache before timing.
    baseline, full, rows, log = launch(command)
    assert not rows and 'checkpoint_save_ms=' not in log and not directory.exists()
    assert baseline['retired_submissions'] == baseline['retired_releases'] == 2
    end, continued, rows, log = launch(command, *flags)
    assert end == baseline and continued['history'] == full['history']
    assert continued['current'] == full['current']
    saved = [int(r['calls']) for r in rows if r['checkpoint_rotation'] == 'saved']
    assert len(saved) >= 3 and len(saved) == log.count('checkpoint_save_ms=')
    files = sorted(directory.iterdir(), key=lambda f: int(f.stem))
    assert [int(f.stem) for f in files] == saved[-2:] and not directory.stat().st_mode & 0o077
    assert all(not f.stat().st_mode & 0o077 for f in files)
    assert sum(f.stat().st_size for f in files) == int(rows[-1]['bytes'])
    state = files[0]
    original = state.stat()
    load = ['--checkpoint-load', state]
    for extra in ([], rotate(root / 'resumed', count=1)[1:]):
        end, resumed, attempts, log = launch(command, '--native-checkpoint', *load, *extra)
        assert end == baseline and resumed['current'] == full['current']
        ms, calls, events = map(int, re.search(r'checkpoint_load_ms=(\d+) calls=(\d+) events=(\d+)', log).groups())
        assert calls == int(state.stem) and calls < end['service_count']
        assert resumed['history'] == [e for e in full['history'] if e['event'] > events]
        if extra:
            assert int(attempts[0]['calls']) == calls + 4 and len(list((root / 'resumed').iterdir())) == 1
        else:
            assert not attempts
    assert launch(command, *flags, *load, reason='checkpoint_directory_create') == int(state.stem)
    near = int(state.stem) + 1
    end, _, attempts, _ = launch(command, *rotate(root / 'near', interval=near), *load)
    assert end == baseline and int(attempts[0]['calls']) == near
    budget = max(f.stat().st_size for f in files) + 1024
    limited = root / 'limited'
    end, _, attempts, _ = launch(command, *rotate(limited, count=8, budget=budget))
    assert end == baseline and all(int(row['bytes']) <= budget for row in attempts)
    assert list(limited.iterdir()) == [limited / files[-1].name]
    assert state.stat().st_ino == original.st_ino and state.stat().st_mtime_ns == original.st_mtime_ns
    torn = root / 'torn'
    with state.open('rb') as f:
        torn.write_bytes(f.read(128))
    torn.chmod(0o600)
    assert launch(command, *rotate(root / 'invalid'), '--checkpoint-load', torn, reason='checkpoint_invalid') == 0
    assert not (root / 'invalid').exists()
    end, _, failures, _ = launch(command, *rotate(root / 'small', budget=64))
    assert end == baseline and failures[-1]['reason'] == 'checkpoint_byte_limit'
    assert not list((root / 'small').iterdir())

    # The fifth service is nested inside an outstanding once callback.
    once = prepare(build, root / 'once-targets', 1)
    end, _, attempts, _ = launch(once, *rotate(root / 'deferred', interval=5))
    assert [(r['calls'], r['reason']) for r in attempts] == [('5', 'checkpoint_pending_once'), ('7', 'none')]
    assert not (root / 'deferred/5.ps5state').exists() and (root / 'deferred/7.ps5state').is_file()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(sys.argv[1]).resolve(), Path(tmp))
