"""Successful byte loads must stay on the native owner and precise misses must exit."""
import os
import subprocess
import sys


def check(ok, why):
    if not ok:
        raise RuntimeError(why)


env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
           PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1')
job = subprocess.run([sys.argv[1]], capture_output=True, text=True, env=env, timeout=15)
if job.returncode == 77:
    sys.exit(77)
if job.returncode:
    sys.stderr.write(job.stderr)
    job.check_returncode()


def rows(tag):
    return [dict((k, int(v)) for k, v in (field.split('=') for field in line.split()[1:]))
            for line in job.stderr.splitlines() if line.startswith(tag+' ')]


good, faults, scan = rows('ARM_COLD')
check(good['charges'] == 28 and not good['checked'] and not good['memory'], 'valid MOVZX left owner')
check(faults['memory'] == 28 and faults['charges'] == good['charges'], 'imprecise MOVZX fault')
check(scan['charges'] == 4096*4 and not scan['checked'] and not scan['memory'], 'non-native page scan')
memory = rows('ARM_COLD_MEMORY')
if memory:
    check(memory[-1]['proofs'] == 1 and memory[-1]['reuse'] == 4095, 'unexpected grant count')
