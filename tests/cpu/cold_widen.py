"""Budget-split sign and zero extensions must stay native until the deliberate fault."""
import os
import subprocess
import sys

env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
           PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1')
job = subprocess.run([sys.argv[1]], capture_output=True, text=True, env=env, timeout=15)
if job.returncode == 77:
    sys.exit(77)
if job.returncode:
    sys.stderr.write(job.stderr)
    job.check_returncode()
valid, fault = [dict((k, int(v)) for k, v in (item.split('=') for item in line.split()[1:]))
                for line in job.stderr.splitlines() if line.startswith('ARM_COLD ')]
if valid['charges'] != 4*4*11*10 or valid['memory'] or valid['checked']:
    raise RuntimeError('extended moves used checked execution')
if fault['memory'] != 1 or fault['charges'] != valid['charges']+3:
    raise RuntimeError('denied read retired an instruction')
