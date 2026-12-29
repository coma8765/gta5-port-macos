"""Require exact first-visit and warm routing for immediate stores."""
import os
import subprocess
import sys

env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
           PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1', PS5_FEX_TIMING='0')


def run(*args):
    p = subprocess.run([sys.argv[1], *args], capture_output=True, text=True, env=env, timeout=12)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    return p.stderr.splitlines()


run()
lines = run('--diagnose')
owner = [dict((k, int(v)) for k, v in (item.split('=') for item in row.split()[1:]))
         for row in lines if row.startswith('ARM_COLD ')]
fex = [list(map(int, row.split()[1:])) for row in lines if row.startswith('FEX_FRAME ')]
compiles = [list(map(int, row.split()[1:])) for row in lines if row.startswith('FEX_COMPILE ')]
if not len(owner) == len(fex) == len(compiles) == 2:
    raise RuntimeError('missing compiler counters')
for frame, (o, f, c) in enumerate(zip(owner, fex, compiles), 1):
    n = 128 if frame == 1 else 128*16
    if not (o['frame'] == f[0] == c[0] == frame and o['charges'] == n and f[1] == n*2 and
            o['compiled'] == 128 and not any((o['memory'], o['checked'], f[3], f[19], *c[1:4]))):
        raise RuntimeError(f'wrong store ownership {o} {f} {c}')
