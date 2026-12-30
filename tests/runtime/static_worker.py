"""Exercise locally generated ARM64 owners and a checked refusal with no game files."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


def check(build, fixture, folder):
    clean = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
    env = dict(clean, PS5_EXPERIMENT_ARM_STATIC='1', PS5_FEX_TIMING='1')
    a, b = folder / 'first game', folder / 'second'
    games = {a: 11, b: 23}
    for game, count in games.items():
        subprocess.run([fixture, game, str(count), 'static'], check=True)
    cmd = [sys.executable, '-B', ROOT / 'tools/arm_prebuild.py', '--build-dir', build]
    def prepare(game):
        p = subprocess.run([*cmd, '--source', game], env=env, capture_output=True, text=True)
        assert not p.returncode, p.stderr[-1000:]
        report, = [json.loads(s.partition(' ')[2]) for s in p.stderr.splitlines() if s.startswith('ARM_PREBUILD ')]
        worker = Path(p.stdout.strip())
        assert worker.parent.parent == build / '.arm-static' and worker.name == 'ps5_live'
        assert report['cache_hit'] == (report['compile_ms'] == 0)
        if (game / 'Media/Modules').is_dir() and not report['cache_hit']:
            assert report['library_images'] == 1
        assert report['identity_ms'] >= 0 and report['verify_ms'] >= 0
        if report['cache_hit']:
            assert report['discovery_ms'] == report['generation_ms'] == report['emit_ms'] == 0
        else:
            assert 0 < report['discovery_ms'] < report['emit_ms']
            assert report['generation_ms'] == report['emit_ms'] - report['discovery_ms']
            assert report['image_units'] >= 2
            assert 0 < report['slowest_resume_ms'] <= report['compile_ms']
            assert 0 < max(report['owner_ms'], report['slowest_image_ms']) <= report['compile_ms']
            assert 1 <= report['compile_workers'] <= report['compile_cpu_limit']
        return worker, report['cache_hit']

    def run(worker, source, count, *, reference=False, reports=None):
        # Generated builds expose Unicorn through checkpoint diagnostics.
        flags = ['--unicorn', '--checkpoint-observe-from', '1'] if reference else ['--native-arm64']
        p = subprocess.run([worker, source, '--execute-session', *flags, '--validate-runtime'],
                           env=clean if reference else env, capture_output=True, text=True, timeout=240)
        assert p.returncode == 1, (p.returncode, p.stderr[-500:])
        assert 'ARM_LAUNCH ' not in p.stderr
        info = json.loads(p.stdout)
        if count is None:
            assert info['reason'] == 'arm_program_not_admitted' and not info['executed'], info
            assert 'ARM_STATIC_OWNER ' not in p.stderr
            return
        assert p.stderr.count('ARM_STATIC_OWNER admitted=1') == int(not reference), p.stderr[-500:]
        assert info['reason'] == 'unresolved_call' and info['service_count'] == count + 3, info
        if reports is not None:
            assert info['abnormal_termination_reports'] == reports, info
        report, = [json.loads(line) for line in p.stderr.splitlines()
                   if line.startswith('{"type":"runtime_validation"')]
        assert report['service_count'] == info['service_count'] and report['worker_lifecycle']
        assert report['current'] and report['history'] and not report['worker_retirements_dropped']
        return report['current'], report['history'], report['worker_lifecycle']

    # Resolve all three core libraries on a signed ARM64 worker. The guest
    # checks individual returns and reaches the marker only after a failed
    # once callback, a successful retry and a cached third call.
    core = folder / 'core'
    subprocess.run([fixture, core, '1', 'core'], check=True)
    worker, _ = prepare(core)
    current, _, _ = run(worker, core, 12)
    assert current['nid'] == 'BBBBBBBBBBB' and current['args'][:3] == [1, 2, (1 << 64) - 1], current

    # Check platform lifecycle and polling at the actual guest ABI boundary.
    platform = folder / 'platform'
    subprocess.run([fixture, platform, '1', 'platform'], check=True)
    worker, _ = prepare(platform)
    current, _, _ = run(worker, platform, 21, reports=1)
    # System name, disconnected status, plugin init/fini log and stereo route.
    assert current['nid'] == 'BBBBBBBBBBB', current
    assert current['args'][:4] == [int.from_bytes(b'PS5\0', 'little'), 0, 13, 0x20001], current

    # The guest branches on disconnected, cancelled and stale sends before
    # reporting the pool budget, absent authorities, HTTP status and reachability.
    offline = folder / 'offline'
    subprocess.run([fixture, offline, '1', 'offline'], check=True)
    worker, _ = prepare(offline)
    current, history, _ = run(worker, offline, 25)
    assert current['nid'] == 'BBBBBBBBBBB' and current['args'][:4] == [8192, 0, 0, 0], current
    assert [row['result'] for row in history if row['nid'] == 'rbqZig38AT8'] == [
        0x80431063, 0x817b1080, 0x817b1100], history

    # The plugin initializer must see its caller's finished VR setup. The
    # results report cancellation for setup and the half-finished save.
    dialogs = folder / 'dialogs'
    subprocess.run([fixture, dialogs, '1', 'dialogs'], check=True)
    worker, _ = prepare(dialogs)
    current, _, _ = run(worker, dialogs, 21)
    assert current['nid'] == 'BBBBBBBBBBB' and current['args'][:4] == [1, 13, 1, 42], current

    # NetCtl returns disconnected after plugin init and delivers both callbacks
    # once in slot order. Term drops the third registration before its poll.
    network = folder / 'net-plugin'
    subprocess.run([fixture, network, '1', 'net-plugin'], check=True)
    worker, _ = prepare(network)
    current, _, _ = run(worker, network, 12)
    assert current['nid'] == 'BBBBBBBBBBB' and current['args'][:3] == [13, 35, 42], current

    # Each multi-submit must replay both buffers in order. The guest clears
    # the destination between calls and checks the release and the pattern.
    multi = folder / 'agc-multi'
    subprocess.run([fixture, multi, '1', 'agc-multi'], check=True)
    worker, _ = prepare(multi)
    paused = subprocess.run([worker, multi, '--execute-session', '--native-arm64', '--stop-after-first-submission'],
                            env=env, capture_output=True, check=True, timeout=60)
    boundary = json.loads(paused.stdout)
    assert boundary['reason'] == 'submission_ready'
    assert boundary['retired_submissions'] == boundary['retired_releases'] == 0
    current, history, _ = run(worker, multi, 10)
    assert current['nid'] == 'BBBBBBBBBBB' and current['args'][:4] == [0x11000100, 0x02480203, 99, 4], current
    assert [e['nid'] for e in history[-6:]] == [
        '6nths4DHNrs', 'AAeX-U5-P3M', 'vieBRwlh1Lw', '6UzEidRZwkg', '+T8Xo6LtFJI', 'HF3YllT3mXU']

    expected = {game: run(build / 'ps5_live', game, count, reference=True)
                for game, count in games.items()}
    with ThreadPoolExecutor(max_workers=2) as pool:
        first, other = pool.map(prepare, [a, a])
    assert first[0] == other[0] and (first[1] or other[1])
    initial = run(first[0], a, games[a])
    assert initial == expected[a]
    second, _ = prepare(b)
    assert first[0] != second
    alternate = run(second, b, games[b])
    assert alternate == expected[b]
    warm, hit = prepare(a)
    assert hit and warm == first[0]
    replay = run(warm, a, games[a])
    assert replay == initial
    run(warm, b, None)
    # Damage only the generated synthetic entry. Rebuild it before checking reuse.
    first[0].with_name('manifest.json').write_bytes(b'\xff')
    assert prepare(a) == (first[0], False)
    assert prepare(a) == (first[0], True)
    # Verify a second immutable RX identity without executing an application.
    # The generated module's single RET needs an entry, but no graph of its own.
    from native_libraries import callback_image, library
    app = folder / 'multi'
    (app / 'sce_sys').mkdir(parents=True)
    (app / 'sce_sys/param.json').write_text('{}')
    main = callback_image('guest', 'guest')
    main[512:516] = bytes.fromhex('90 eb 00 c3')
    (app / 'eboot.bin').write_bytes(main)
    prx = app / 'Media/Modules/guest.prx'
    prx.parent.mkdir(parents=True)
    # Two NOPs before the library's RET require independent resume data
    # in the same signed worker as the main image. Leave byte 512 a gap.
    guest = library()
    guest[513:515] = b'\x90\x90'
    prx.write_bytes(guest)
    original, _ = prepare(app)
    assert prepare(app) == (original, True)
    changed = guest.copy()
    changed[512] ^= 1  # An uncompiled gap is also part of the library identity.
    prx.write_bytes(changed)
    assert prepare(app)[0] != original
    prx.write_bytes(guest)
    assert prepare(app) == (original, True)

    digest = hashlib.sha256((a / 'eboot.bin').read_bytes()).hexdigest()
    timed = dict(env, PS5_ARM_LAUNCH_TIMING='1')
    # EOF cancels the unused standby without preparing or executing an image.
    p = subprocess.run([*cmd, '--standby'], env=timed, input='', capture_output=True, text=True)
    assert p.returncode == 0 and not p.stdout and 'ARM_' not in p.stderr

    # Queue an immediate selection while the interpreter imports the compiler.
    stamp = time.monotonic_ns()
    request = json.dumps(dict(source=str(b), selected=digest, selection_ns=stamp, launch_ns=stamp))
    p = subprocess.run([*cmd, '--standby'], env=dict(timed, PS5_ARM_SPAWN_NS=str(stamp)),
                       input=request, capture_output=True, text=True, timeout=240)
    assert p.returncode == 1 and json.loads(p.stdout)['executed'] is False
    assert 'ARM_STATIC_OWNER ' not in p.stderr
    # Mismatched selection fails in extraction, before exec or admission.
    report, = [json.loads(s.partition(' ')[2]) for s in p.stderr.splitlines()
               if s.startswith('ARM_LAUNCH ')]
    assert report['selection_during_preload']
    assert report['spawn_to_ready_ms'] == report['launch_to_ready_wait_ms'] > 0
    assert report['launch_to_request_ms'] >= report['launch_to_ready_wait_ms']

    # Warm A must retire the same services. This fixture never flips.
    p = subprocess.run([*cmd, '--source', a, '--launch', '--execute-session', '--native-arm64',
                        '--validate-runtime'], env=dict(timed, PS5_SELECTED_EXECUTABLE_SHA256=digest),
                       capture_output=True, text=True, timeout=240)
    assert p.returncode == 1 and json.loads(p.stdout)['service_count'] == 14
    report, entry, owner = [json.loads(s.partition(' ')[2]) for s in p.stderr.splitlines()
                            if s.startswith(('ARM_PREBUILD ', 'ARM_LAUNCH '))]
    assert report['cache_hit']
    assert entry['selection_to_entry_ms'] >= report['selection_to_prepared_ms'] >= report['total_ms']
    assert owner['selection_to_admission_ms'] >= entry['selection_to_entry_ms'] >= entry['exec_ms']
    assert owner['entry_to_admission_ms'] >= owner['admission_ms'] > 0


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(sys.argv[1]), sys.argv[2], Path(tmp))
