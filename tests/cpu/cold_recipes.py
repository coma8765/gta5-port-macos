"""Exercise real checked owner teardown and reuse across independent processes."""
import os
import subprocess
import sys
import tempfile


def run(root, mode, expected, reads, writes, hints):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_AOT_CACHE='',
               PS5_EXPERIMENT_ARM_COLD='1', PS5_ARM_COLD_CASE=mode, PS5_ARM_CACHE_ROOT=root)
    p = subprocess.run([sys.argv[1], '--engine'], env=env, capture_output=True, text=True, timeout=8)
    if p.returncode == 77:
        sys.exit(77)
    sys.stderr.write(p.stderr)
    p.check_returncode()

    def records(tag):
        return [dict(field.split('=') for field in row.split()[1:])
                for row in p.stderr.splitlines() if row.startswith(tag + ' ')]

    summary, = records('ARM_RECIPE_SESSION')
    first, last = records('ARM_COLD_HOT')
    if tuple(int(summary[k]) for k in ('reads', 'writes', 'hinted')) != (reads, writes, hints):
        raise RuntimeError('wrong cache activity')
    if int(first['queued']) != hints or int(last['published']) != 1 or not int(last['invocations']):
        raise RuntimeError('wrong sampling threshold or no locally optimized execution')
    if [row['status'] for row in records('ARM_RECIPE')] != expected:
        raise RuntimeError('unexpected recipe status')


with tempfile.TemporaryDirectory() as root:
    run(root, 'warm', ['missing', 'stored'], 0, 1, 0)
    run(root, 'warm', ['hit'], 1, 0, 1)
    run(root, 'cold', [], 0, 0, 0)
