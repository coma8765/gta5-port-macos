"""Exercise each reached family independently, then replace one site's text."""
from pathlib import Path
import os
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_checked_forms import checked_forms, require


def run(name, *, timed=True, trace=True):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1', PS5_FEX_TIMING=str(int(timed)))
    if trace:
        env['PS5_ARM_COLD_CASE'] = 'cold'
    job = subprocess.run([sys.argv[1], name], text=True, capture_output=True, env=env, timeout=8)
    if job.returncode == 77:
        sys.exit(77)
    job.check_returncode()
    lines = job.stderr.splitlines()
    if not trace:
        require(not any(line.startswith('ARM_CHECKED_') for line in lines), 'inactive diagnostics')
        return
    result = checked_forms(lines)
    if name == 'native':
        for phase in result.values():
            require(not phase['calls'] and not phase['forms'] and not phase['elapsed_ns'],
                    'classified an unattempted instruction')
        return
    require(result['startup']['timed'] == timed and bool(result['startup']['elapsed_ns']) == timed,
            'timing mode')
    sites = [line.split() for line in lines if line.startswith('ARM_CHECKED_SITE ')]
    gaps = [line.split() for line in lines if line.startswith('ARM_COLD_GAP ')]
    require(len(sites) == 1 and all(r[1] == '1' for r in sites+gaps), 'expected a session ordinal')
    require(int(sites[0][2]) == result['through_1940']['calls'], 'site reconciliation')
    require(result['gameplay']['calls'] == 3, 'wrong window')
    return lines, result


if __name__ == '__main__':
    run('native')
    for name, expected in {
        'unpack': ('vunpcklps', 128, 'reg', 'semantics'),
        'splat': ('vpbroadcastd', 256, 'reg', 'semantics'),
        'perm': ('vpermilps', 128, 'reg', 'semantics'),
        'aligned': ('vmovaps_load', 256, 'base', 'alignment'),
        'mov': ('mov_imm', 32, 'reg', 'semantics'),
        'test': ('test_imm', 32, 'reg', 'semantics'),
        'byte': ('add_imm', 8, 'reg', 'semantics'),
        'prefix': ('mov_load', 32, 'segment', 'prefix'),
        'vex': ('vaddss', 32, 'reg', 'semantics'),
        'wide': ('vxorps', 256, 'reg', 'semantics'),
        'memory': ('mov_store', 64, 'base', 'memory'),
        'sib': ('or', 32, 'sib', 'semantics'),
        'unknown': ('unknown', 0, 'unknown', 'semantics'),
    }.items():
        _, report = run(name)
        first, = report['startup']['forms']
        require(tuple(first[k] for k in ('family', 'bits', 'addressing', 'reason')) == expected,
                'wrong classification for '+name)
        require(first['retries'] == int(name == 'sib') and first['calls'] == 1+first['retries'],
                'lost refill accounting')
    logs, changed = run('rewrite')
    last, = changed['gameplay']['forms']
    require(last['family'] == 'test_imm' and last['after_invalidation'] == 1 and
            len(changed['through_1940']['forms']) == 2, 'stale classification')
    for tag in ('ARM_CHECKED_FORM 1940', 'ARM_CHECKED_TOTAL 1 ', 'ARM_CHECKED_TOTAL 1821', 'FEX_FRAME 1 '):
        try:
            checked_forms(row for row in logs if not row.startswith(tag))
        except ValueError:
            continue
        raise RuntimeError('accepted incomplete ledger '+tag)
    run('mov', timed=False)
    run('mov', trace=False)
