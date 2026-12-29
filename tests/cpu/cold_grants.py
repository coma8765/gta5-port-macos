"""Reconcile resolution paths with independent guest effects and denial totals."""
import os
import subprocess
import sys

def run(trace, mode=None):
    cmd = [sys.argv[1]] + (['--trace'] if trace else [])
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    if mode is not None:
        env['PS5_ARM_COLD_GRANTS'] = mode
    result = subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=10)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()

    def rows(tag):
        return [dict((k, int(v)) for k, v in (x.split('=') for x in line.split()[1:]))
                for line in result.stderr.splitlines() if line.startswith(tag+' ')]

    cpu = rows('ARM_COLD')
    grants = rows('ARM_COLD_GRANTS')
    services = rows('ARM_COLD_SERVICES')
    clocks = rows('ARM_COLD_MEMORY')
    if (len(cpu) != 13 or len(services) != 13 or len(rows('ARM_COLD_ADMISSION')) != 13*trace
            or len(grants) != 13*(trace and mode == '1')):
        raise RuntimeError('missing owner or wrong trace mode')
    for i, g in enumerate(grants):
        if g['frame'] != i+1:
            raise RuntimeError('missing grant boundary')
        def total(field):
            return sum(g[k+'_'+field] for k in ('scalar', 'vector', 'stack', 'service'))
        if (total('read_reuse') > total('reuse') or
                total('grants')+total('read_grants')+total('denied') != total('proofs')):
            raise RuntimeError('missing or duplicated access')
        if (cpu[i]['memory'] != g['stack_guard']+g['vector_guard']+total('denied')-g['service_denied']
                or g['handoffs'] != services[i]['calls']+services[i]['declined']):
            raise RuntimeError('owner denial or handoff mismatch')
        if clocks and any(clocks[i][k] != v for k, v in (
                ('reuse', total('reuse')), ('proofs', total('proofs')),
                ('slow', total('denied')), ('unaligned', g['unaligned']))):
            raise RuntimeError('detailed diagnostic mismatch')
    return ([(row['charges'], row['entries'], row['memory']) for row in cpu], services), grants

active, g = run(True, '1')
for trace, mode in ((False, None), (False, '1'), (True, None), (True, '0'), (True, '01')):
    other, _ = run(trace, mode)
    if other != active:
        raise RuntimeError('grant selection changed execution')

def expect(frame, **delta):
    for key, value in delta.items():
        diff = g[frame-1][key] - (g[frame-2][key] if frame > 1 else 0)
        if value != diff:
            raise RuntimeError(f'frame {frame} {key} expected {value}, observed {diff}')

for n in (1, 2):
    expect(n, scalar_reuse=1, scalar_proofs=1, scalar_refills=2-n, scalar_grants=1,
           vector_reuse=1, vector_proofs=0, stack_reuse=1, stack_proofs=1,
           stack_refills=2-n, stack_grants=1)
expect(3, unaligned=2, vector_guard=1, stack_guard=1, vector_proofs=0, stack_proofs=0)
expect(4, scalar_proofs=2, scalar_refills=2, scalar_denied=1, scalar_grants=0, scalar_read_grants=1)
expect(5, scalar_proofs=1, scalar_refills=1, scalar_denied=1, scalar_grants=0)
for n in (6, 7):
    expect(n, slots=1, slot_fills=7-n, slot_denied=0, handoffs=1, revoked=1,
           service_proofs=1, service_refills=7-n, service_grants=1,
           scalar_proofs=7-n, scalar_reuse=0, scalar_refills=0)
expect(8, slots=1, slot_fills=1, slot_denied=1, service_proofs=0, handoffs=0,
       stack_proofs=1, stack_denied=0)
for n in (9, 10):
    expect(n, scalar_proofs=2, scalar_refills=2, scalar_read_grants=1, scalar_read_reuse=1,
           vector_read_reuse=1, vector_proofs=0, scalar_denied=n-9, scalar_grants=10-n)
expect(11, scalar_proofs=2, scalar_read_grants=1, scalar_read_reuse=0,
       scalar_denied=1, service_grants=1, handoffs=1, revoked=2)
expect(12, scalar_proofs=2, scalar_read_grants=1, scalar_read_reuse=0, scalar_denied=1)
expect(13, scalar_proofs=3, scalar_read_grants=1, scalar_read_reuse=1,
       vector_read_reuse=1, scalar_denied=2)
