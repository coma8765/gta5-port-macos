"""Run only the signed C3 fixture in fresh processes. No title or profile inputs."""
import math
import os
import statistics
import subprocess
import sys


def run(exe, mode):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_CONTINUOUS='1', PS5_FEX_PRIMARY='1', PS5_FEX_PREFIX_POLLS='1',
               PS5_FEX_MULTIBLOCK='0', PS5_FEX_AOT_CACHE='')
    p = subprocess.run([exe, mode], capture_output=True, text=True, env=env, timeout=15)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    rows = p.stdout.splitlines()
    states = [row.split()[1:] for row in rows if row.startswith('state ')]
    if [int(row[0]) for row in states] != list(range(9)):
        raise RuntimeError(f'{mode} missing fixture')
    if mode == 'reference':
        return states, {}
    stats = {k: int(v) for row in rows if not row.startswith('state ')
             for k, v in (item.split('=') for item in row.split())}
    if stats['total_ns'] != sum(v for k, v in stats.items() if k not in ('total_ns', 'loop_ns', 'bytes')):
        raise RuntimeError('noncontiguous startup clocks')
    if mode == 'checked':
        def counters(tag):
            row, = [line for line in p.stderr.splitlines() if line.startswith(tag+' ')]
            return list(map(int, row.split()[1:]))
        frame = counters('FEX_FRAME')
        _, compiled, ns, size, _ = counters('FEX_COMPILE')
        if (frame[1:3] != [24576, 24575] or frame[3] <= 0 or frame[5] or
                compiled < 8192 or not 0 < ns <= stats['first_inclusive_ns']):
            raise RuntimeError('control missed the checked compiler or had startup fallback')
        stats.update(compiled=compiled, nested_compile_ns=ns, bytes=size, checked_calls=frame[3])
    if min(stats.values()) <= 0:
        raise RuntimeError('missing measurement')
    return states, stats


def main(exe, samples):
    oracle, _ = run(exe, 'reference')
    results = {'native': [], 'checked': []}
    for i in range(samples):
        for mode in list(results)[::1 if i%2 == 0 else -1]:
            states, stats = run(exe, mode)
            for actual, ref in zip(states, oracle):
                # Engine exposes XMM0's low half. The vector store also checks
                # both halves. The direct Unicorn oracle exposes EFLAGS too.
                if actual != (ref if mode == 'native' else ref[:-2]):
                    raise RuntimeError(f'{mode} fixture {ref[0]} mismatched the oracle')
            results[mode].append(stats)
    print(f'diagnostic samples={samples} blocks=8192 loop_iterations=8192 fixtures=9')
    for mode, rows in results.items():
        for key in rows[0]:
            values = sorted(r[key] for r in rows)
            print(mode, key, f'median={statistics.median(values)}',
                  f'p95={values[math.ceil(.95*samples)-1]}', f'max={values[-1]}')
        print(mode, 'at_or_over_70ms', sum(r['total_ns'] >= 70_000_000 for r in rows))


if __name__ == '__main__':
    if sys.argv[2:] not in ([], ['--benchmark']):
        sys.exit('cold_backend.py executable [--benchmark]')
    main(sys.argv[1], 31 if sys.argv[2:] else 1)
