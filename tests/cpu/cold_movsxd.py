"""Verify checked calls independently of the architectural comparison."""
import os
import subprocess
import sys

env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
           PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1', PS5_FEX_TIMING='1')
job = subprocess.run([sys.argv[1]], env=env, text=True, capture_output=True, timeout=15)
if job.returncode == 77:
    sys.exit(77)
if job.returncode:
    sys.stderr.write(job.stderr)
    job.check_returncode()
rows = job.stderr.splitlines()
owner = [dict((k, int(v)) for k, v in (item.split('=') for item in row.split()[1:]))
         for row in rows if row.startswith('ARM_COLD ')]
frames = [list(map(int, row.split()[1:])) for row in rows if row.startswith('FEX_FRAME ')]
if len(owner) != 3 or len(frames) != 3:
    raise RuntimeError('missing owner or FEX records')
for i, loops in enumerate((1, 10)):
    if (owner[i]['charges'] != loops*4096*3 or owner[i]['checked'] or
            frames[i][3] or frames[i][19]):
        raise RuntimeError('MOVSXD loop used a fallback')
if owner[0]['compiled'] != owner[1]['compiled'] or owner[2]['memory'] != 4:
    raise RuntimeError('unexpected recompilation or denial')
print(job.stdout, end='')
