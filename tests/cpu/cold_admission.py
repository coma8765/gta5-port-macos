"""Check aggregate admission counters against synthetic checked-owner executions."""
import os
import subprocess
import sys


def check(ok, why):
    if not ok:
        raise RuntimeError(why)


def run(trace):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1')
    cmd = [sys.argv[1]] + (['--trace'] if trace else [])
    job = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=10)
    if job.returncode == 77:
        sys.exit(77)
    if job.returncode:
        sys.stderr.write(job.stderr)
        job.check_returncode()

    def rows(tag):
        records = []
        for line in job.stderr.splitlines():
            if line.startswith(tag + ' '):
                record = {k: int(v) for k, v in (s.split('=') for s in line.split()[1:])}
                check(record.pop('frame') == len(records)+1, 'wrong sequence')
                records.append(record)
        return records

    cpu, hot = rows('ARM_COLD'), rows('ARM_COLD_HOT')
    check(len(cpu) == len(hot) == 8, 'missing cold owner')
    check(cpu[0]['compiled'] == 2 and not cpu[0]['checked'] and
          cpu[1]['checked'] >= 257 and cpu[1]['unsupported'] == 257, 'wrong checked handoff')
    check([h['queued'] for h in hot] == [0]*7+[1], 'promotion threshold changed')
    memory = rows('ARM_COLD_MEMORY')
    if memory:
        check(memory[0]['proofs'] == 1 and memory[0]['reuse'] == 256 and
              memory[1]['proofs'] == 258 and memory[1]['reuse'] == 256, 'grant survived handoff')
    admission, shapes, weight = map(rows, ('ARM_COLD_ADMISSION', 'ARM_COLD_SHAPES', 'ARM_COLD_WEIGHT'))
    check(len(admission) == len(shapes) == len(weight) == 8*trace, 'diagnostic routing')
    expected = ['two_memory', 'checked', 'two_vector', 'many', 'condition', 'no_flags', None, 'eligible']
    for i, (a, s, w) in enumerate(zip(admission, shapes, weight)):
        check(sum(s.values()) == a['hot'] and sum(w.values())+a['warmup'] == a['taken'],
              'unattributed branch')
        check(a['backward'] == min(i+1, 7) and a['eligible'] == (i >= 6), 'incorrect shape count')
        shape = expected[i]
        if shape:
            check(s[shape] == 1 and w[shape] == (1 if i == 7 else 193), 'wrong ' + shape)
        else:
            check(a['hot'] == 6 and not s['eligible'], '63 edges reached threshold')
    if trace:
        last = admission[-1]
        check(last['with_memory'] == 3 and last['with_vector'] == last['negative'] ==
              last['live_flags'] == last['other_condition'] == 1, 'lost split attributes')
    return [[row[k] for k in ('charges', 'entries', 'checked', 'compiled', 'invalidations')] for row in cpu]


if __name__ == '__main__':
    check(run(False) == run(True), 'tracing changed execution')
