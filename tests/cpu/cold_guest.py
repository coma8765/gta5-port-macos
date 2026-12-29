"""Prove actual owner entries and distinguish checked attempts from Unicorn work."""
import os
import subprocess
import sys


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def run(exe, *args, enabled=True):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD=str(int(enabled)))
    p = subprocess.run([exe, *args], capture_output=True, text=True, env=env, timeout=12)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    print(p.stdout, end='')
    lines = p.stderr.splitlines()
    rows = [dict((k, int(v)) for k, v in (x.split('=') for x in row.split()[1:]))
            for row in lines if row.startswith('ARM_COLD ')]
    fex = [list(map(int, row.split()[1:])) for row in lines if row.startswith('FEX_FRAME ')]
    if enabled:
        require(len(rows) == len(fex) > 0, 'missing cold owner')
        links = [dict((k, int(v)) for k, v in (x.split('=') for x in row.split()[1:]))
                 for row in lines if row.startswith('ARM_COLD_LINKS ')]
        require(len(rows) == len(links), 'missing link accounting')
        if '--exercise' in args:
            hot = [dict((k, int(v)) for k, v in (x.split('=') for x in row.split()[1:]))
                   for row in lines if row.startswith('ARM_COLD_HOT ')]
            require(len(hot) == len(rows) and hot[1]['queued'] == 1 and
                    rows[1]['publish_ns'] - rows[0]['publish_ns'] ==
                    hot[1]['publish_ns'] - hot[0]['publish_ns'],
                    'missing or unaccounted warm promotion')
            first, warm = links[:2]
            require(warm['invocations']-first['invocations'] == 31 and
                    warm['direct_hits']-first['direct_hits'] == 31*8191,
                    'self loop did not stay in generated code')
            faults = links[2]
            require(faults['direct_negative_hits']-warm['direct_negative_hits'] == 2 and
                    faults['direct_service_hits'] > warm['direct_service_hits'],
                    'checked or service boundary was not linked precisely')
        for row, frame in zip(rows, fex):
            require(row['frame'] == frame[0] and row['checked'] == frame[3] and not row['full'],
                    'unattributed checked call or exhausted slab')
    else:
        require(not rows and fex, 'control activated compiler')
    return rows, fex


if __name__ == '__main__':
    run(sys.argv[1], enabled=False)
    rows, fex = run(sys.argv[1], '--exercise')
    first, warm, faults, rewritten, spin = rows
    require(first['charges'] == 17 and first['checked'] == first['unsupported'] == 1 and
            first['entries'] == 7 and first['compiled'] >= 3 and first['bytes'] and
            first['setup_ns'] and first['compile_ns'] and first['publish_ns'] and
            fex[0][1] == 20 and fex[0][19] == 1, 'LAHF or service handoff')
    require(warm['charges'] - first['charges'] == 31*8192*3 and
            all(warm[k] == first[k] for k in ('misses', 'compiled', 'checked')) and
            fex[1][19] == fex[0][19], 'warm branch re-entered checked execution')
    require(faults['memory'] == 2 and rewritten['invalidations'] > faults['invalidations'],
            'missing fault or stale second page')
    require(spin['checked'] == rewritten['checked'] and spin['charges'] >= rewritten['charges']+32,
            'checked self loop')
    print('startup', first)
    # Existing differential covers every prefix cut, vector recovery, stops,
    # faulting accesses and repeated one-instruction fallback.
    chain, _ = run(sys.argv[2], '--prefix')
    require(chain[-1]['charges'] and chain[-1]['checked'], 'prefix differential did not cross backends')
