"""Exercise each reached family independently, then replace one site's text."""
from pathlib import Path
import os
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_checked_forms import checked_forms, require
from arm_checked_compiles import checked_compiles


def run(name, *, timed=True, trace=True, terminal=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1', PS5_FEX_TIMING=str(int(timed)))
    if trace:
        env['PS5_ARM_COLD_CASE'] = 'cold'
    args = [sys.argv[1], name]
    if terminal:
        args.append('terminal')
    job = subprocess.run(args, text=True, capture_output=True, env=env, timeout=8)
    if job.returncode == 77:
        sys.exit(77)
    job.check_returncode()
    lines = job.stderr.splitlines()
    if not trace:
        require(not any(line.startswith('ARM_CHECKED_') for line in lines), 'inactive diagnostics')
        return
    final = [line.split() for line in lines if line.startswith('ARM_CHECKED_TERMINAL_')]
    if terminal:
        require(not any(line.startswith(('ARM_CHECKED_TOTAL ', 'ARM_CHECKED_FORM ',
                                         'ARM_CHECKED_CYCLE_FORM ', 'FEX_FRAME '))
                        for line in lines), 'invented a frame')
        if name == 'native':
            require(not final, 'empty terminal profile')
            return
        total, form = final
        site, = [line.split() for line in lines if line.startswith('ARM_CHECKED_SITE ')]
        require(total[0] == 'ARM_CHECKED_TERMINAL_TOTAL' and form[0] == 'ARM_CHECKED_TERMINAL_FORM'
                and len(form) == 10 and form[5:8] == total[1:] == site[2:]
                and bool(int(total[3])) == timed, 'terminal accounting')
        return form
    require(not final, 'duplicate terminal profile after frame')
    result = checked_forms(lines)
    compilation = checked_compiles(lines)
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
    if name == 'sib':
        require(compilation['startup']['visits']['retry'] == dict(calls=1, misses=0),
                'refill counted as compiler miss')
    if name in ('mov', 'rewrite'):
        first, = compilation['startup']['forms']
        require(first['family'] == 'mov_imm' and first['start'] == first['trigger'] == 'first'
                and first['relation'] == 'entry' and first['blocks'] == 1 and first['bytes'] > 0,
                'first checked start lost')
        if name == 'rewrite':
            second, = compilation['gameplay']['forms']
            require(second['family'] == 'test' and second['start'] == 'after_clear' and
                    second['trigger'] == 'later' and second['relation'] == 'entry',
                    'stale compiled form after mutation')
        else:
            require(not compilation['gameplay']['blocks'], 'cache hit counted as compiler miss')
    return lines, result


if __name__ == '__main__':
    run('native')
    run('native', terminal=True)
    run('mov', terminal=True, trace=False)
    for name, expected in {
        'unpack': ('vunpcklps', 128, 'reg', 'semantics'),
        'splat': ('vpbroadcastd', 256, 'reg', 'semantics'),
        'perm': ('vpermilps', 128, 'reg', 'semantics'),
        'aligned': ('vmovaps_load', 256, 'base', 'alignment'),
        'mov': ('mov_imm', 32, 'reg', 'semantics'),
        'test': ('test', 8, 'reg', 'semantics'),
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
        if name in ('mov', 'unknown', 'memory', 'aligned', 'sib'):
            form = run(name, terminal=True, timed=name != 'unknown')
            require((form[1], int(form[2]), *form[3:5]) == expected and
                    list(map(int, form[5:7]+form[8:])) ==
                    [first[k] for k in ('calls', 'retired', 'retries', 'after_invalidation')],
                    'terminal mismatch for '+name)
        require(first['retries'] == int(name == 'sib') and first['calls'] == 1+first['retries'],
                'lost refill accounting')
    logs, changed = run('rewrite')
    for tag in ('ARM_CHECKED_COMPILE 1940 ', 'ARM_CHECKED_VISIT 1 retry ', 'FEX_COMPILE 1821 '):
        try:
            checked_compiles(row for row in logs if not row.startswith(tag))
        except ValueError:
            continue
        raise RuntimeError('accepted incomplete compiler ledger '+tag)
    last, = changed['gameplay']['forms']
    require(last['family'] == 'test' and last['after_invalidation'] == 1 and
            len(changed['through_1940']['forms']) == 2, 'stale classification')
    for tag in ('ARM_CHECKED_FORM 1940', 'ARM_CHECKED_TOTAL 1 ', 'ARM_CHECKED_TOTAL 1821', 'FEX_FRAME 1 '):
        try:
            checked_forms(row for row in logs if not row.startswith(tag))
        except ValueError:
            continue
        raise RuntimeError('accepted incomplete ledger '+tag)
    run('mov', timed=False)
    run('mov', trace=False)
