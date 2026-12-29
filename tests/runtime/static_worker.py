"""Exercise two locally generated owners and a checked refusal with no game files."""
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
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
    env.update(PS5_EXPERIMENT_ARM_STATIC='1', PS5_FEX_TIMING='1')
    a, b = folder / 'first game', folder / 'second'
    for game, count in [(a, 11), (b, 23)]:
        subprocess.run([fixture, game, str(count), 'static'], check=True)
    cmd = [sys.executable, '-B', ROOT / 'tools/arm_prebuild.py', '--build-dir', build]
    def prepare(game):
        p = subprocess.run([*cmd, '--source', game], env=env, capture_output=True, text=True)
        assert not p.returncode, p.stderr[-1000:]
        report, = [json.loads(s.partition(' ')[2]) for s in p.stderr.splitlines() if s.startswith('ARM_PREBUILD ')]
        worker = Path(p.stdout.strip())
        assert worker.parent.parent == build / '.arm-static' and worker.name == 'ps5_live'
        assert report['cache_hit'] == (report['compile_ms'] == 0)
        assert report['identity_ms'] >= 0 and report['verify_ms'] >= 0
        if report['cache_hit']:
            assert report['discovery_ms'] == report['generation_ms'] == report['emit_ms'] == 0
        else:
            assert 0 < report['discovery_ms'] < report['emit_ms']
            assert report['generation_ms'] == report['emit_ms'] - report['discovery_ms']
            assert report['image_units'] >= 2
            assert 0 < max(report['owner_ms'], report['slowest_image_ms']) <= report['compile_ms']
        return worker, report['cache_hit']

    with ThreadPoolExecutor(max_workers=2) as pool:
        first, other = pool.map(prepare, [a, a])
    assert first[0] == other[0] and (first[1] or other[1])
    second, _ = prepare(b)
    assert first[0] != second and prepare(a) == (first[0], True)
    for worker, source, count in [(first[0], a, 11), (second, b, 23), (first[0], b, None)]:
        p = subprocess.run([worker, source, '--execute-session', '--native-arm64', '--validate-runtime'],
                           env=env, capture_output=True, text=True, timeout=240)
        assert p.returncode == 1, (p.returncode, p.stderr[-500:])
        assert 'ARM_LAUNCH ' not in p.stderr
        info = json.loads(p.stdout)
        if count is None:
            assert info['reason'] == 'arm_program_not_admitted' and not info['executed'], info
            assert 'ARM_STATIC_OWNER ' not in p.stderr
        else:
            assert p.stderr.count('ARM_STATIC_OWNER admitted=1') == 1, p.stderr[-500:]
            assert info['reason'] == 'unresolved_call' and info['service_count'] == count + 3, info
    # Damage only the generated synthetic entry. Rebuild it before checking reuse.
    first[0].with_name('manifest.json').write_bytes(b'\xff')
    assert prepare(a) == (first[0], False)
    assert prepare(a) == (first[0], True)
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
