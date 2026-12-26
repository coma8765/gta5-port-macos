"""Compare linked execution to Unicorn including fault, code-write and stop boundaries."""
import os
import subprocess
import sys
from fex_regions_aot import IMAGE


def check(mode, timed):
    env = {k:v for k,v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_MULTIBLOCK='1', PS5_FEX_CONTINUOUS='1',
               PS5_FEX_PREFIX_POLLS='1', PS5_EXPERIMENT_ARM_NATIVE=mode,
               PS5_FEX_TIMING=str(timed))
    p = subprocess.run([sys.argv[1]], env=env, input=IMAGE, stderr=subprocess.PIPE)
    if p.returncode:
        sys.stderr.buffer.write(p.stderr)
        p.check_returncode()
    records = [list(map(int, line.split()[1:])) for line in p.stderr.splitlines()
               if line.startswith(b'ARM_NATIVE ')]
    sites = [list(map(int, line.split()[1:])) for line in p.stderr.splitlines()
             if line.startswith(b'ARM_CALLSITE ')]
    if mode == '1' and timed:
        assert sites
        for seq, pc, calls, empty, retired, known in sites:
            assert 1 <= seq <= 6 and calls > 0 and 0 <= empty <= calls
            assert retired >= calls - empty and known in (0, 1)
        for frame in range(1, 7):
            rows = [r for r in sites if r[0] == frame]
            assert len(rows) <= 32 and len(set(r[1] for r in rows)) == len(rows)
            assert rows == sorted(rows, key=lambda r: (-r[2], r[1]))
    else:
        assert not sites
    if mode == '0':
        assert not records
        return
    assert [r[0] for r in records] == list(range(1,7))
    for seq, probes, entries, charges, blocks, checks, rejects, fallback, ns in records:
        assert probes >= entries > 0 and charges >= entries and blocks >= entries
        assert timed or not ns
    assert records[0][3] > 3000
    assert records[1][3] == records[0][3] and records[1][6] == 1
    assert records[2][3] > records[1][3] and records[2][5] >= 3
    assert records[-1][3] == records[-2][3]
    return [r[:-1] for r in records]


if __name__ == '__main__':
    check('0', 0)
    assert check('1', 1) == check('1', 0)
