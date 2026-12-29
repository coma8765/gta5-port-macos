"""Separate successful cold publications from checked compiler work."""
import os
import subprocess
import sys


def invoke(compiler, diagnose, fixture=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_AOT_CACHE='', PS5_EXPERIMENT_ARM_COLD=str(int(compiler)))
    args = ['--compile-fixture'] if fixture else ['--diagnose'] if diagnose else []
    p = subprocess.run([sys.argv[1], *args],
                       capture_output=True, env=env, text=True, timeout=8)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode:
        print(p.stderr, file=sys.stderr)
        p.check_returncode()
    return p.stdout, p.stderr.splitlines()


def records(lines, name):
    return [dict((k, int(v)) for k, v in (x.split('=') for x in row.split()[1:]))
            for row in lines if row.startswith(name + ' ')]


ref, _ = invoke(False, False)
plain, quiet = invoke(True, False)
native, lines = invoke(True, True)
if native != ref or plain != ref or len(ref.splitlines()) != 132:
    raise RuntimeError('checked and native state mismatch')
for label in ('ARM_COLD_CHANGE', 'ARM_COLD_REBUILD', 'ARM_CHECKED_REBUILD'):
    if records(quiet, label):
        raise RuntimeError('enabled diagnostics without a trace')

def expect(actual, **expected):
    for key, value in expected.items():
        if actual[key] != value:
            raise RuntimeError(f'{key}: {actual[key]} != {value} in {actual}')


def costs(row, groups, suffix=''):
    return sum(row[field+suffix] for field in groups)


generations = records(lines, 'ARM_COLD_REBUILD')
changes = records(lines, 'ARM_COLD_CHANGE')
checked = records(lines, 'ARM_CHECKED_REBUILD')
fex = [list(map(int, row.split()[1:])) for row in lines if row.startswith('FEX_COMPILE ')]
owner = records(lines, 'ARM_COLD')
links = records(lines, 'ARM_COLD_LINKS')
if not all(len(table) == 11 for table in (generations, changes, checked, fex, owner, links)):
    raise RuntimeError('missing, duplicate or unsupported compile records')
for frame, (g, c, h, (seq, count, ns, _, _), n, edges) in enumerate(
        zip(generations, changes, checked, fex, owner, links), 1):
    writes = min(8, frame-1)
    # Two modified bodies, three with disjoint source bytes. Both extra
    # data epochs discard all five while leaving checked code in place.
    overlap = 2*writes
    disjoint = 5*(frame-1)-overlap
    expect(c, frame=frame, writes=writes, rx_maps=1, rights=int(frame >= 10), unmaps=int(frame >= 11),
           rollbacks=0, unknown=0, lost_overlap=overlap, lost_disjoint=disjoint, lost_unknown=0)
    expect(g, frame=frame, first=5, overlap=overlap, disjoint=disjoint, unknown=0, overflow=0)
    expect(n, frame=frame, invalidations=frame-1, compiled=5*frame)
    expect(edges, frame=frame, indirect_hits=frame, recompiled=overlap+disjoint)
    expect(h, frame=frame, first=2, after_clear=writes*2, clears=writes, starts_at_clear=writes*2,
           same=0, unresolved=0, unresolved_ns=0)
    classes = ('first', 'after_clear', 'same', 'unresolved')
    if (frame, costs(h, classes), costs(h, classes, '_ns')) != (seq, count, ns):
        raise RuntimeError('checked compilation misattributed')
    groups = ('first', 'overlap', 'disjoint', 'unknown', 'overflow')
    if costs(g, groups) != n['compiled'] or costs(g, groups, '_ns') > n['compile_ns']+n['publish_ns']:
        raise RuntimeError('native compilation misattributed')
for table in (changes, generations, checked):
    print(table[-1])

# Exact values are synthetic callback counters, independent of host clocks.
_, simulated = invoke(True, True, True)
expected = [
    'ARM_CHECKED_VISIT 1 first 1 1',
    'ARM_CHECKED_VISIT 1 later 2 2',
    'ARM_CHECKED_VISIT 1 retry 1 1',
    'ARM_CHECKED_VISIT 1 unknown 0 0',
    'ARM_CHECKED_COMPILE 1 mov_imm 32 reg first first entry 1 12 56',
    'ARM_CHECKED_COMPILE 1 add_imm 32 reg first first successor 1 16 64',
    'ARM_CHECKED_COMPILE 1 mov_imm 32 reg same retry entry 1 13 48',
    'ARM_CHECKED_COMPILE 1 test_imm 32 reg after_clear later entry 1 10 56',
    'ARM_CHECKED_COMPILE 1 unknown 0 unknown unresolved unknown unknown 2 17 16',
]
actual = [row for row in simulated if row.startswith(('ARM_CHECKED_COMPILE ', 'ARM_CHECKED_VISIT '))]
if sorted(actual) != sorted(expected):
    raise RuntimeError(f'incorrect compile attribution {actual}')
