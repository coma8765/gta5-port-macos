"""Check all six aligned forms and isolate fault recovery from the warm path."""
import os
import subprocess
import sys

for lazy in (0, 1):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1', PS5_FEX_TIMING='1',
               PS5_FEX_LAZY_STATE=str(lazy), PS5_FEX_VECTOR_HINTS=str(lazy),
               PS5_FEX_BANKS=str(1-lazy))
    job = subprocess.run([sys.argv[1]], env=env, text=True, capture_output=True, timeout=15)
    if job.returncode == 77:
        sys.exit(77)
    if job.returncode:
        sys.stderr.write(job.stderr)
        job.check_returncode()
    lines = job.stderr.splitlines()
    owner = [dict((k, int(v)) for k, v in (item.split('=') for item in row.split()[1:]))
             for row in lines if row.startswith('ARM_COLD ')]
    frames = [list(map(int, row.split()[1:])) for row in lines if row.startswith('FEX_FRAME ')]
    if len(owner) != 3 or len(frames) != 3:
        raise RuntimeError('missing VMOV counters')
    first, warm, tail = owner
    if (first['charges'] != 6*7 or warm['charges'] != 65*6*7 or warm['checked'] or
            frames[1][1] != 65*6*8 or frames[1][3] or frames[1][19] or
            first['compiled'] != warm['compiled'] or tail['memory'] != 36):
        raise RuntimeError(f'unexpected aligned VMOV counters {owner} {frames}')
    print(f'lazy={lazy}', job.stdout, end='')
