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
    stimulus = 'testonly' if '--stop-after-checkpoint' in command else None
    p = subprocess.run(command, env=env, text=True, input=stimulus, capture_output=True, timeout=180)
    assert p.returncode == status, (p.returncode, p.stderr[-1600:], p.stdout[-600:])
    return p


def owner(binary, lazy):
    result = run([binary], 0, PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1',
                 PS5_FEX_MULTIBLOCK='1', PS5_FEX_PREFIX_POLLS='1', PS5_FEX_LAZY_STATE=lazy)
    log = result.stderr
    if 'scoped_return_controls' in log:
        offers, log = log.split('scoped_return_done', 1)
        admitted = [int(row.split()[2]) for row in offers.splitlines() if row.startswith('ARM_SCOPED_RET ')]
        assert admitted == [2, 2, 1, 0, 0, 0], offers
    rows = log.splitlines()
    assert [row for row in rows if row.startswith('checkpoint_native_allocation')] == [
        'checkpoint_native_allocation cause=gpu_fence', 'checkpoint_native_allocation cause=extent',
        'checkpoint_native_allocation cause=alias', 'checkpoint_native_allocation cause=split_grants'], rows
    counts = [[int(n) for n in row.split()[2:]] for row in rows if row.startswith('ARM_OWNER ')]
    assert len(counts) == 3 and counts[0] == counts[1], result.stderr
    native, checked, gaps = counts[-1]
    assert native and not checked and gaps, counts
    # One refused owner plus the cold, continuing and restored engines.
    totals = [row for row in rows if row.startswith('FEX_FALLBACK total ')]
    assert totals == ['FEX_FALLBACK total {}'] * 4, totals


def graphics(live, fixture, replay):
    with tempfile.TemporaryDirectory() as tmp:
        root, saved = Path(tmp) / 'graphics', Path(tmp) / 'state'
        run([fixture, root, '2', 'graphics-split'], 0)
        script = Path(__file__).resolve().parents[2] / 'tools/arm_prebuild.py'

        def launch(*args, reason='unresolved_call'):
            command = [sys.executable, '-B', script, '--build-dir', live, '--source', root, '--launch']
            success = reason in ('checkpoint_saved', 'submission_ready')
            p = run([*command, '--auto', '--validate-runtime', *args], 0 if success else 1)
            info = json.loads(p.stdout)
            assert info['reason'] == reason, (info, p.stderr[-1200:])
            assert 'CPU_BACKEND native-arm64' in p.stderr and 'CPU_BACKEND unicorn' not in p.stderr, p.stderr
            if '--native-checkpoint' in args:
                assert 'checkpoint_arm_admitted=1 fex_reference_paths=' in p.stderr, p.stderr
            return info, p.stderr

        cold, _ = launch()
        assert cold['retired_submissions'] == cold['retired_releases'] == 2 and cold['shader_calls'] == 2
        assert cold['workers_started'] == cold['workers_exited'] == 1 and cold['worker_calls'] >= 3, cold
        assert cold['nid'] == 'BBBBBBBBBBB' and cold['mapped_bytes'] == 16384
        # The opt-in diagnostic ends on the trigger, before a second submission
        # or the terminal unresolved import. Normal saves below still continue.
        sys.path.insert(0, str(script.parent))
        from reference_replay import observation
        from analyze_gpu_submission import decode
        packet = Path(tmp) / 'root.ps5s'
        row, _ = launch('--capture-command-root', packet, reason='submission_ready')
        meta, *_ = decode(packet.read_bytes())
        assert meta['origin'] == 2 and meta['words'] == row['command_words'] > 0
        assert row['capture_file'] == 'saved' and row['retired_submissions'] == meta['resources'] == 0
        for trigger, count in (('calls', 6), ('submission', 1)):
            folder = Path(tmp) / trigger
            folder.mkdir()
            row, log = launch('--native-checkpoint', '--checkpoint-save', folder / 'guest.ps5state',
                              '--checkpoint-after-' + trigger, str(count), '--stop-after-checkpoint',
                              reason='checkpoint_saved')
            (folder / 'stdout.log').write_text(json.dumps(row))
            (folder / 'stderr.log').write_text(log)
            observation(folder, dict(package=None, trigger=trigger, count=count))
        saved_run, log = launch('--native-checkpoint', '--checkpoint-save', saved,
                                '--checkpoint-after-submission', '1')
        assert log.count('checkpoint_save_ms=') == 1 and saved.stat().st_mode & 0o077 == 0
        print('split submission=1 save_ms=', log.split('checkpoint_save_ms=')[1].split()[0])
        restored, log = launch('--native-checkpoint', '--checkpoint-load', saved)
        assert log.count('checkpoint_load_ms=') == 1
        print('split load_ms=', log.split('checkpoint_load_ms=')[1].split()[0])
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

        refused = Path(tmp) / 'refused'
        for extra in (['--unicorn'], ['--extended-mappings'], ['--guest-clock-divisor', '2'],
                      ['--capture-submission', Path(tmp) / 'single'], ['--stop-after-first-submission']):
            run([Path(live) / 'ps5_live', root, '--auto', '--native-checkpoint', '--checkpoint-load',
                 saved, '--gpu-capture-dir', refused, *extra], 2)
            assert not refused.exists()

        # A CPU exit after successful GPU work is not a rejected submission.
        clean = Path(tmp) / 'clean'
        launch('--native-checkpoint', '--checkpoint-load', saved, '--gpu-capture-dir', clean)
        assert not (clean / 'rejected.ps5gpu').exists()

        root = Path(tmp) / 'reject'
        run([fixture, root, '2', 'graphics-reject'], 0)
        state = Path(tmp) / 'before-rejection'
        baseline, _ = launch(reason='unsupported_scoped_submission')
        keys = ('guest_pc', 'service_count', 'worker_calls', 'workers_exited', 'retired_submissions',
                'retired_releases', 'command_words', 'mapped_bytes')
        for name, flags, count in (
                ('cold', [], 2),
                ('continue', ['--native-checkpoint', '--checkpoint-save', state,
                              '--checkpoint-after-submission', '1'], 2),
                ('restore', ['--native-checkpoint', '--checkpoint-load', state], 1)):
            directory = Path(tmp) / name
            info, log = launch(*flags, '--gpu-capture-dir', directory, reason='unsupported_scoped_submission')
            assert info['retired_submissions'] == info['retired_releases'] == 2
            assert all(info[k] == baseline[k] for k in keys), (baseline, info)
            assert log.count('checkpoint_save_ms=') == int(name == 'continue')
            assert log.count('checkpoint_load_ms=') == int(name == 'restore')
            index = (directory / 'stream.ps5gpu').read_text().splitlines()
            assert ('missing_prefix' in index) == (name == 'restore')
            assert [int(s.split()[3]) for s in index if s.startswith('submit ')] == list(range(3-count, 3))
            assert sum(s.startswith('retire ') for s in index) == count
            assert index[-1].startswith(f'end {count} ')
            assert (directory / 'rejected.ps5gpu').is_file() and not (directory / str(count + 1)).exists()
            # A known mismatch between the two decoders must never be counted as reproduction.
            dest = Path(tmp) / (name + '-out')
            result = run([replay, directory, '--render', '--output', dest], 1)
            rows = [json.loads(line) for line in result.stdout.splitlines()]
            attempt, summary = rows[-2:]
            assert attempt['type'] == 'rejected_attempt' and attempt['sequence'] == 3, rows
            assert attempt['reason'] == info['reason'] and attempt['stage'] == 'execute'
            assert summary['submissions'] == attempt['after'] == count and summary['frames'] == 0
            if name == 'restore':
                assert attempt['replay'] == 'missing_evidence' and not dest.exists(), rows
            else:
                assert attempt['replay'] == 'mismatch' and attempt['resources_complete'], rows
        launch('--native-checkpoint', '--checkpoint-load', state, '--gpu-capture-dir', directory,
               reason='capture_directory_create')


if __name__ == '__main__':
    if len(sys.argv) == 2:
        for lazy in ('0', '1'):
            owner(sys.argv[1], lazy)
    else:
        graphics(*sys.argv[1:])
