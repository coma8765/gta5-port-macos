"""Small generated controls for the native automatic checkpoint contract."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(command, status, **settings):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
    env.update(PS5_FEX_TIMING='1', **settings)
    p = subprocess.run(command, env=env, text=True, capture_output=True, timeout=180)
    assert p.returncode == status, (p.returncode, p.stderr[-1600:], p.stdout[-600:])
    return p


def owner(binary):
    result = run([binary], 0, PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1',
                 PS5_FEX_MULTIBLOCK='1', PS5_FEX_PREFIX_POLLS='1', PS5_FEX_LAZY_STATE='1')
    log = result.stderr
    if 'scoped_return_controls' in log:
        offers, log = log.split('scoped_return_done', 1)
        admitted = [int(row.split()[2]) for row in offers.splitlines() if row.startswith('ARM_SCOPED_RET ')]
        assert admitted == [2, 2, 1, 0, 0, 0], offers
    rows = log.splitlines()
    counts = [[int(n) for n in row.split()[2:]] for row in rows if row.startswith('ARM_OWNER ')]
    assert len(counts) == 3 and counts[0] == counts[1], result.stderr
    native, checked, gaps = counts[-1]
    assert native and not checked and gaps, counts
    # One refused owner plus the cold, continuing and restored engines.
    totals = [row for row in rows if row.startswith('FEX_FALLBACK total ')]
    assert totals == ['FEX_FALLBACK total {}'] * 4, totals


def graphics(live, fixture):
    with tempfile.TemporaryDirectory() as tmp:
        root, saved = Path(tmp) / 'graphics', Path(tmp) / 'state'
        run([fixture, root, '2', 'graphics'], 0)
        command = [live, root]
        if Path(live).is_dir():
            script = Path(__file__).resolve().parents[2] / 'tools/arm_prebuild.py'
            command = [sys.executable, '-B', script, '--build-dir', live, '--source', root, '--launch']

        def launch(*args, reason='unresolved_call'):
            p = run([*command, '--auto', '--validate-runtime', *args], 1)
            info = json.loads(p.stdout)
            assert info['reason'] == reason, (info, p.stderr[-1200:])
            assert 'CPU_BACKEND fexcore' in p.stderr and 'CPU_BACKEND unicorn' not in p.stderr, p.stderr
            if '--native-checkpoint' in args:
                assert 'checkpoint_arm_admitted=1 fex_reference_paths=' in p.stderr, p.stderr
            return info, p.stderr

        cold, _ = launch()
        assert cold['retired_submissions'] == cold['retired_releases'] == 2 and cold['shader_calls'] == 2
        assert cold['workers_started'] == cold['workers_exited'] == 1 and cold['worker_calls'] >= 3, cold
        assert cold['nid'] == 'BBBBBBBBBBB' and cold['mapped_bytes'] == 16384
        saved_run, log = launch('--native-checkpoint', '--checkpoint-save', saved,
                                '--checkpoint-after-submission', '1')
        assert log.count('checkpoint_save_ms=') == 1 and saved.stat().st_mode & 0o077 == 0
        restored, log = launch('--native-checkpoint', '--checkpoint-load', saved)
        assert log.count('checkpoint_load_ms=') == 1
        validation, = [json.loads(line) for line in log.splitlines()
                       if line.startswith('{"type":"runtime_validation"')]
        assert any(worker['origin'] == 'restored' and worker['dispatches'] > 0
                   for worker in validation['worker_lifecycle'] if worker['generation'] > 1), validation
        for key in ('nid', 'guest_pc', 'trap_pc', 'return_pc', 'service_count', 'retired_submissions', 'retired_releases',
                    'workers_started', 'workers_exited', 'worker_calls', 'graphics_submission', 'mapped_bytes', 'command_words', 'shader_calls', 'agc_version'):
            assert cold[key] == saved_run[key] == restored[key], (key, cold, saved_run, restored)
        launch('--native-checkpoint', '--checkpoint-load', saved, '--scoped-seconds', '120',
               reason='checkpoint_incompatible')
        bad = Path(tmp) / 'damaged'
        with saved.open('rb') as source:
            bad.write_bytes(source.read(128))
        bad.chmod(0o600)
        launch('--native-checkpoint', '--checkpoint-load', bad, reason='checkpoint_invalid')


if __name__ == '__main__':
    if len(sys.argv) == 2:
        owner(sys.argv[1])
    else:
        graphics(*sys.argv[1:])
