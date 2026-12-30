"""Generated developer loop. Run with python3 -B SCRIPT SOURCE_DIR RELEASE_BUILD_DIR early|late."""
import hashlib
import json
import math
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
import tempfile
from time import perf_counter_ns


def main(source, build, placement):
    trigger = {'early': ['--checkpoint-after-calls', '6'],
               'late': ['--checkpoint-after-submission', '1']}[placement]
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
    env['PS5_FEX_TIMING'] = '1'
    with tempfile.TemporaryDirectory() as tmp:
        root, state = Path(tmp) / 'graphics', Path(tmp) / 'state'
        subprocess.run([build / 'scoped_validation_fixture', root, '2', 'graphics'],
                       check=True, env=env, timeout=30)
        command = [sys.executable, '-B', source / 'tools/arm_prebuild.py', '--build-dir',
                   build, '--source', root, '--launch', '--auto', '--validate-runtime']
        keys = ('reason', 'nid', 'guest_pc', 'trap_pc', 'return_pc', 'service_count',
                'retired_submissions', 'retired_releases', 'workers_started', 'workers_exited',
                'worker_calls', 'graphics_submission', 'mapped_bytes', 'command_words',
                'shader_calls', 'agc_version')

        def launch(mode):
            args = {'warm': [], 'cold': [],
                    'save': ['--native-checkpoint', '--checkpoint-save', state,
                             *trigger],
                    'load': ['--native-checkpoint', '--checkpoint-load', state]}[mode]
            start = perf_counter_ns()
            p = subprocess.run(command + args, env=env, capture_output=True, text=True, timeout=180)
            wall = (perf_counter_ns() - start) / 1e6
            log = p.stderr
            assert p.returncode == 1 and 'CPU_BACKEND native-arm64' in log and 'CPU_BACKEND unicorn' not in log, log[-2000:]
            prebuild, = [json.loads(s.split(' ', 1)[1]) for s in log.splitlines() if s.startswith('ARM_PREBUILD ')]
            assert mode == 'warm' or prebuild['cache_hit'], prebuild
            info = json.loads(p.stdout)
            assert info['reason'] == 'unresolved_call' and info['nid'] == 'BBBBBBBBBBB', info
            assert info['retired_submissions'] == info['retired_releases'] == info['shader_calls'] == 2
            assert info['workers_started'] == info['workers_exited'] == 1 and info['mapped_bytes'] == 16384
            val, = [json.loads(s) for s in log.splitlines() if s.startswith('{"type":"runtime_validation"')]
            record = {'mode': mode, 'wall_ms': wall, 'prebuild_ms': prebuild['total_ms']}
            if args:
                assert 'checkpoint_arm_admitted=1 fex_reference_paths=' in log, log[-1500:]
                row, = re.findall(r'checkpoint_' + mode + r'_ms=(\d+) calls=(\d+) events=(\d+)', log)
                record['transfer_ms'], record['calls'], record['events'] = map(int, row)
            if mode == 'load' and placement == 'late':
                assert any(w['origin'] == 'restored' and w['dispatches'] > 0
                           for w in val['worker_lifecycle'] if w['generation'] > 1)
            return record, {k: info[k] for k in keys}, val

        _, evidence, full = launch('warm')
        save, continued, saved = launch('save')
        assert continued == evidence and saved['history'] == full['history'] and saved['current'] == full['current']
        suffix = [c for c in full['history'] if c['event'] > save['events']]
        assert 0 < len(suffix) < len(full['history']) and 0 < save['calls'] < evidence['service_count']
        history = json.dumps([full['history'], full['current']], sort_keys=True).encode()
        samples = []
        for pair in range(4):
            row = {}
            for mode in (('cold', 'load') if pair % 2 == 0 else ('load', 'cold')):
                rec, stop, val = launch(mode)
                assert stop == evidence and val['current'] == full['current'], (stop, evidence)
                assert val['history'] == (suffix if mode == 'load' else full['history']), val
                if mode == 'load':
                    assert all(rec[k] == save[k] for k in ('calls', 'events'))
                row[mode] = rec
            samples.append(row)
        cold, load = ([r[m]['wall_ms'] for r in samples] for m in ('cold', 'load'))
        delta = median(c - l for c, l in zip(cold, load))
        print(json.dumps(dict(placement=placement, stop=evidence, save=save, archive_bytes=state.stat().st_size,
                              history_sha256=hashlib.sha256(history).hexdigest(),
                              suffix_events=[c['event'] for c in suffix], pairs=samples,
                              cold_ms=median(cold), restored_ms=median(load),
                              restore_transfer_ms=median(r['load']['transfer_ms'] for r in samples),
                              cold_over_restored=median(cold) / median(load),
                              paired_ratio=median(c / l for c, l in zip(cold, load)),
                              paired_saving_ms=delta,
                              cold_total_ms=sum(cold), restored_total_ms=sum(load),
                              save_wall_overhead_ms=save['wall_ms'] - median(cold),
                              save_launch_plus_restores_ms=save['wall_ms'] + sum(load),
                              break_even_reuses=math.ceil(save['transfer_ms'] / delta) if delta > 0 else None),
                         indent=2))


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('Run with assertions enabled')
    main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), sys.argv[3])
