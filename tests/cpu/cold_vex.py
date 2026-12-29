"""Measure only the supported span. Dumps and deliberate faults run afterward."""
import os
import subprocess
import sys


def run(exe, lazy, cold):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD=str(int(cold)),
               PS5_FEX_LAZY_STATE=str(int(lazy)), PS5_FEX_VECTOR_HINTS=str(int(lazy)),
               PS5_FEX_BANKS=str(int(not lazy)))
    job = subprocess.run([exe], env=env, text=True, capture_output=True, timeout=10)
    if job.returncode == 77:
        sys.exit(77)
    if job.returncode:
        sys.stderr.write(job.stderr)
        job.check_returncode()
    rows = job.stderr.splitlines()
    arm = [dict((k, int(v)) for k, v in (item.split('=') for item in row.split()[1:]))
           for row in rows if row.startswith('ARM_COLD ')]
    frames = [list(map(int, row.split()[1:])) for row in rows if row.startswith('FEX_FRAME ')]
    if len(frames) != 3 or len(arm) != 3 * cold:
        raise RuntimeError('unexpected cold routing')
    if cold:
        first, warm, tail = arm
        links = [dict((k, int(v)) for k, v in (item.split('=') for item in row.split()[1:]))
                 for row in rows if row.startswith('ARM_COLD_LINKS ')]
        if len(links) != 3:
            raise RuntimeError('missing vector grouping counters')
        for row, repeats in zip(links, (1, 129)):
            if (row['vector_plans'] != 1 or row['vector_planned'] != 8 or
                    row['vector_runs'] != repeats or row['vector_instructions'] != repeats*8 or
                    row['invocations'] != repeats*26 or row['vector_splits'] or
                    row['vector_lazy'] or row['vector_cuts']):
                raise RuntimeError(f'vector run accounting {row}')
        if not links[-1]['vector_splits']:
            raise RuntimeError('budget cuts never split a run')
        if (first['charges'] != 34 or warm['charges'] != 129*34 or warm['checked'] or
                frames[1][1] != 129*35 or frames[1][3] or frames[1][19] or
                warm['compiled'] != first['compiled'] or warm['publish_ns'] != first['publish_ns'] or
                tail['memory'] != 8):
            raise RuntimeError(f'vector ownership or fault regression {arm} {frames}')
    print(f'cold={int(cold)} lazy={int(lazy)}', job.stdout, end='')


if __name__ == '__main__':
    run(sys.argv[1], False, False)
    run(sys.argv[1], False, True)
    run(sys.argv[1], True, True)
