"""Check aggregate admission counters against synthetic checked-owner executions."""
import os
import subprocess
import sys


def check(ok, why):
    if not ok:
        raise RuntimeError(why)


def check_edges(rows, exact):
    edges, rejects = rows('ARM_COLD_EDGES'), rows('ARM_COLD_EDGE_REJECT')
    check(len(edges) == len(rejects) == 14*exact, 'direct edge routing')
    for e, r in zip(edges, rejects):
        check(e['pairs'] == e['eligible'] + sum(r.values()), 'direct edge partition')
        check(e['eligible'] == e['jump']+e['taken']+e['fallthrough'] == e['warmup']+e['hot'],
              'direct edge warmth')
        check(e['hot'] == e['reached']+e['overlap']+e['removable'] and
              e['removable'] == e['remove_jump']+e['remove_taken']+e['remove_fallthrough'],
              'overlapping direct call credit')
    if exact:
        check(rejects[0]['ram_b'] == 256 and rejects[2]['vector'] >= 256 and
              rejects[10]['elided'] > 0 and rejects[4]['self'] > 0,
              'missing direct edge obstacles')


def direct_cases(cmd, env):
    log = subprocess.run(cmd+['--edges'], capture_output=True, text=True, env=env, timeout=10,
                         check=True).stderr
    def table(prefix):
        return [{k: int(v) for k, v in (s.split('=') for s in line.split()[1:])}
                for line in log.splitlines() if line.startswith(prefix+' ')]
    edges = table('ARM_COLD_EDGES')
    rejects = table('ARM_COLD_EDGE_REJECT')
    check([r['frame'] for r in edges] == [r['frame'] for r in rejects] == list(range(1, 7)),
          'missing edge snapshots')
    first, again, replaced, split, cut, collision = edges
    check(first['pairs'] == first['eligible'] == 138 and
          (first['jump'], first['taken'], first['fallthrough']) == (69, 68, 1),
          'lost direct exit')
    check(first['reached'] == 2 and first['hot'] == 11 and first['overlap'] == 4 and
          first['removable'] == first['remove_jump'] == 5 and not first['collisions'],
          'credited threshold or overlapping pair')
    check(again['hot'] == replaced['hot'] == 16 and again['removable'] == replaced['removable'] == 8
          and replaced['warmup']-again['warmup'] == 6, 'history crossed executable epoch')
    check(split['pairs'] == rejects[3]['split'] == 1 and not split['eligible'] and not cut['pairs'],
          'candidate crossed cancel, checked or partial entry')
    check(collision['warmup'] == 3 and collision['collisions'] == 2 and not collision['hot'],
          'aliased edge inherited training')


def run(trace, mode='', grants=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD='1')
    if grants:
        env['PS5_ARM_COLD_GRANTS'] = '1'
    if mode:
        env['PS5_ARM_COLD_CYCLES'] = mode
    cmd = [sys.argv[1]] + (['--trace'] if trace else [])
    job = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=10)
    if job.returncode == 77:
        sys.exit(77)
    if job.returncode:
        sys.stderr.write(job.stderr)
        job.check_returncode()

    def rows(tag, kind=None):
        records = []
        for line in job.stderr.splitlines():
            if line.startswith(tag + ' '):
                fields = dict(s.split('=') for s in line.split()[1:])
                if kind and fields.pop('kind') != kind:
                    continue
                record = {k: int(v) for k, v in fields.items()}
                check(record.pop('frame') == (1821 if len(records) == 13 else len(records)+1),
                      'wrong sequence')
                records.append(record)
        return records

    cpu, hot = rows('ARM_COLD'), rows('ARM_COLD_HOT')
    check(len(cpu) == len(hot) == 14, 'missing cold owner')
    check(cpu[0]['compiled'] == 2 and not cpu[0]['checked'] and
          cpu[1]['checked'] >= 257 and cpu[1]['unsupported'] == 257, 'wrong checked handoff')
    check([h['queued'] for h in hot] == [0]*7+[1]*7, 'promotion threshold changed')
    memory = rows('ARM_COLD_MEMORY')
    if memory:
        check(memory[0]['proofs'] == 1 and memory[0]['reuse'] == 256 and
              memory[1]['proofs'] == 258 and memory[1]['reuse'] == 256, 'grant survived handoff')
    admission, shapes, weight = map(rows, ('ARM_COLD_ADMISSION', 'ARM_COLD_SHAPES', 'ARM_COLD_WEIGHT'))
    check(len(admission) == len(shapes) == len(weight) == 14*trace and
          len(rows('ARM_COLD_GRANTS')) == 14*(trace and grants),
          'diagnostic routing')
    check(('ARM_CHECKED_FORM ' in job.stderr) == trace, 'lost checked form ledger')
    expected = ['two_memory', 'checked', 'two_vector', 'many', 'condition', 'no_flags', None, 'eligible']
    for i, (a, s, w) in enumerate(zip(admission, shapes, weight)):
        check(sum(s.values()) == a['hot'] and sum(w.values())+a['warmup'] == a['taken'],
              'unattributed branch')
        if i >= 8:
            continue
        check(a['backward'] == min(i+1, 7) and a['eligible'] == (i >= 6), 'incorrect shape count')
        shape = expected[i]
        if shape:
            check(s[shape] == 1 and w[shape] == (1 if i == 7 else 193), 'wrong ' + shape)
        else:
            check(a['hot'] == 6 and not s['eligible'], '63 edges reached threshold')
    cycles = rows('ARM_COLD_CYCLES')
    detail = [line for line in job.stderr.splitlines() if line.startswith('ARM_COLD_CYCLE ')]
    forms = [line.split() for line in job.stderr.splitlines() if line.startswith('ARM_CHECKED_CYCLE_FORM ')]
    exact = trace and mode == 'full'
    sampled = trace and mode == 'sampled'
    check_edges(rows, exact)
    if exact and not grants:
        direct_cases(cmd, env)
    check(len(cycles) == 14*exact and bool(detail) == bool(forms) == exact, 'cycle routing')
    for kind in ('plain', 'linear', 'terminal'):
        histogram = rows('ARM_COLD_LINEAR', kind)
        check(len(histogram) == 14*exact, 'linear routing')
        for h, link in zip(histogram, rows('ARM_COLD_LINKS')):
            bins = [h[k] for k in 'one two three four five six seven eight'.split()]
            check(bins == sorted(bins, reverse=True), 'lost run prefix')
            check(sum(bins)+h['excluded'] == link['invocations'], 'wrong invocation count')
    recurrence = rows('ARM_COLD_RECURRENCE')
    distance = rows('ARM_COLD_DISTANCE', 'direct')
    check(len(recurrence) == len(distance) == 14*sampled, 'sample routing')
    if trace:
        last = admission[7]
        check(last['with_memory'] == 3 and last['with_vector'] == last['negative'] ==
              last['live_flags'] == last['other_condition'] == 1, 'lost split attributes')
    if sampled:
        for total, bins in zip(recurrence, distance):
            n = total['samples']
            check(n == bins['samples'] == total['backward']//total['stride'], 'sample count')
            check(n == sum(bins[k] for k in ('self','bytes32','bytes128','bytes512','bytes4096','farther')),
                  'backward span accounting')
            check(n == sum(bins[k] for k in ('unseen','collision','gap8','gap16','gap32','gap64',
                                             'gap128','gap256','gap1024','longer')), 'gap accounting')
        check(distance[0]['gap8'] == 4 and distance[0]['stable'] == 4, 'short recurrence')
        check(distance[9]['unseen'] > distance[8]['unseen'] and
              distance[9]['stable'] == distance[8]['stable'], 'crossed service')
        check(distance[11]['mixed'] > distance[10]['mixed'], 'missing checked step')
        check(distance[-1]['gap16'] == distance[-1]['stable_native_long'] >= 2 and
              not distance[11]['gap16'], 'ten-step recurrence')
    if exact:
        for summary, totals in zip(cycles, cpu):
            check(summary['attempts'] == totals['checked'] ==
                  sum(summary[k] for k in ('checked', 'zero', 'bulk')), 'checked accounting')
            check(summary['backward'] == sum(summary[k] for k in ('open','unmatched','overlap','laps')),
                  'unattributed return')
            check(summary['events'] <= sum(summary[k] for k in ('native','checked','helpers')),
                  'overlapping event credit')
        check(cycles[0]['laps'] == 255 and cycles[0]['events'] == 510 and
              cycles[1]['laps'] == 255 and cycles[1]['zero'] >= 257, 'unretired LAHF formed a cycle')
        check(cycles[9]['laps'] == cycles[8]['laps'] and
              cycles[9]['open']-cycles[8]['open'] == cycles[9]['external']-cycles[8]['external'] == 65
              and weight[9]['control'] == 2, 'hot acyclic jump became a cycle')
        check(cycles[-1]['to_checked'] == cycles[-1]['to_native'] == 257, 'checked transition loss')
        check(cycles[12]['open']-cycles[11]['open'] == 127 and
              cycles[12]['laps'] == cycles[11]['laps'], 'long path truncated')
        groups = {}
        for line in detail:
            if line.startswith('ARM_COLD_CYCLE frame=1821 '):
                fields = dict(pair.split('=') for pair in line.split()[1:])
                name = fields.pop('shape')
                groups[name] = {k: int(v) for k, v in fields.items()}
        check(sum(g['laps'] for g in groups.values()) == cycles[-1]['laps'], 'lost path')
        expected = {'existing':'one','one_read':'two','reads':'three_four','vector':'two',
                    'live_flags':'one','condition':'one','lea':'two','control':'two','checked':'three_four'}
        check(groups.keys() == expected.keys(), 'wrong path classes')
        for name, size in expected.items():
            g = groups[name]
            check(g['runs'] == 1 and g['laps'] == g[size] == (62 if name == 'existing' else 255) and
                  g['hot'] == (0 if name == 'existing' else 193), 'wrong repeat count for '+name)
        check(groups['one_read']['loads'] == 255 and groups['reads']['loads'] == 510 and
              groups['control']['branches'] == 510 and groups['vector']['vector'] == 255 and
              groups['live_flags']['live'] == 255, 'wrong cycle traits')
        c = groups['checked']
        check(c['charges'] == 1275 and c['native'] == 510 and c['checked'] == 255 and
              forms == [['ARM_CHECKED_CYCLE_FORM','1821','test','8','reg','semantics',
                         '255','255',str(c['checked_ns'])]], 'checked cycle form or timing')
    return [[row[k] for k in ('charges', 'entries', 'checked', 'compiled', 'invalidations')] for row in cpu]


if __name__ == '__main__':
    reference = run(False)
    test = subprocess.run([sys.argv[1], '--linear'], capture_output=True, text=True, check=True, timeout=10)
    data = [dict(item.split('=') for item in line.split()[1:]) for line in test.stderr.splitlines()
            if line.startswith('ARM_COLD_LINEAR ')]
    check(len(data) == 3, 'missing synthetic histogram')
    for h, excluded, two, three in zip(data, [3,2,1], [1,2,2], [1,1,2]):
        check([int(h[k]) for k in ('excluded','one','two','three','eight','ram','stores','vectors')]
              == [excluded,6,two,three,1,10,1,1], 'bad cuts or repeated loop count')
    check(reference == run(True, 'full', grants=True), 'combined diagnostics changed execution')
    for trace, mode in ((True, ''), (False, 'full'), (True, 'full'), (True, 'sampled')):
        check(reference == run(trace, mode), 'tracing changed execution')
