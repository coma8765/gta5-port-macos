"""Compare linked execution to Unicorn including fault, code-write and stop boundaries."""
import os
from pathlib import Path
import subprocess
import sys
from fex_regions_aot import IMAGE

if not __debug__:
    raise RuntimeError('native dispatch checks require Python assertions')


def check(timed, explicit=False):
    env = {k:v for k,v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_MULTIBLOCK='1', PS5_FEX_PREFIX_POLLS='1', PS5_FEX_TIMING=str(timed))
    if explicit:
        env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1')
    p = subprocess.run([sys.argv[1]], env=env, input=IMAGE, stderr=subprocess.PIPE)
    if p.returncode:
        sys.stderr.buffer.write(p.stderr)
        p.check_returncode()
    lines = p.stderr.splitlines()
    records = [list(map(int, line.split()[1:])) for line in lines
               if line.startswith(b'ARM_NATIVE ')]
    # No embedded hints or external plan. Time the first live validation once,
    # even when nothing can be precompiled and text changes on later frames.
    warm = [line for line in lines if line.startswith(b'ARM_WARM ')]
    row, = warm
    fields = dict(item.split(b'=') for item in row.split()[1:])
    if (int(fields.pop(b'wall_ns')) <= 0 or
            fields != {b'regions': b'0', b'compile_ns': b'0', b'bytes': b'0'} or
            lines.index(row) >= next(i for i, line in enumerate(lines) if line.startswith(b'ARM_NATIVE ')) or
            records[0][5:7] != [1, 0]):
        raise RuntimeError('invalid ARM preparation evidence')
    sites = [list(map(int, line.split()[1:])) for line in lines
             if line.startswith(b'ARM_CALLSITE ')]
    check_dispatch(lines, records, timed)
    if timed:
        assert sites
        for seq, pc, calls, empty, retired, known in sites:
            assert 1 <= seq <= 8 and calls > 0 and 0 <= empty <= calls
            assert retired >= calls - empty and known in (0, 1)
        assert any(seq == 6 and pc == 0x1700040 and retired and not known
                   for seq, pc, _, _, retired, known in sites), sites
        for frame in range(1, 9):
            rows = [r for r in sites if r[0] == frame]
            assert len(rows) <= 32 and len(set(r[1] for r in rows)) == len(rows)
            assert rows == sorted(rows, key=lambda r: (-r[2], r[1]))
    else:
        assert not sites
    assert [r[0] for r in records] == list(range(1,9))
    for seq, probes, entries, charges, blocks, checks, rejects, fallback, ns in records:
        assert probes >= entries > 0 and charges >= entries and blocks >= entries
        assert timed or not ns
    assert records[1][3] == records[0][3] and records[1][6] == 1
    assert records[1][7] > records[0][7], "changed bytes did not reach FEX"
    assert records[2][3] > records[1][3] and records[2][5] >= 3
    # CMP, JE, ADD, RET are generated. The new return address needs one FEX ADD.
    assert records[5][3] - records[4][3] == 4, records
    assert records[5][7] - records[4][7] == 1, records
    return [r[:-1] for r in records]


def check_dispatch(lines, records, detailed):
    stats = [list(map(int, line.split()[1:])) for line in lines if line.startswith(b'ARM_DISPATCH ')]
    events = [line.split()[1:] for line in lines if line.startswith(b'ARM_DISPATCH_TRACE ')]
    transfers = [list(map(int, line.split()[1:])) for line in lines if line.startswith(b'ARM_TRANSFERS ')]
    enabled = detailed and '--dispatch-stats' in sys.argv
    if not enabled:
        assert not events and not stats and not transfers
    fex = [list(map(int, line.split()[1:])) for line in lines if line.startswith(b'FEX_FRAME ')]
    assert [r[0] for r in fex] == [r[0] for r in records]
    if enabled:
        sys.path.append(str(Path(__file__).resolve().parents[2] / 'tools'))
        from arm_runtime_criteria import trace_counts
        assert len(stats) == len(events) == len(transfers) == len(records)
    fully_native = {1: 320*13, 3: 320*13, 7: 8, 8: 0}
    previous = (0, 0, 0, 0)
    for i, (arm, checked) in enumerate(zip(records, fex)):
        seq = arm[0]
        current = arm[2], arm[3], checked[3], checked[19]
        entries, work, calls, reference = (a-b for a, b in zip(current, previous))
        previous = current
        # A service or cancellation must not introduce a zero-progress call.
        if seq in fully_native:
            expected = fully_native[seq]
            assert (entries, work, calls, reference) == (int(expected > 0), expected, 0, 0)
        if enabled:
            trace = trace_counts(*(word.decode() for word in events[i]))
            assert (seq, *stats[i][5:]) == trace and stats[i][0] == seq
            assert (trace[2], trace[3], trace[6]) == (entries, calls, reference)
    if enabled:
        # Both the admitted owner (O) and adapter (D) can enter once.
        # Only adapter entries contribute to ARM_DISPATCH.outer.
        def with_owner(i):
            counters = stats[i][1:]
            counters[4] += events[i][1].count(b'O')
            return counters
        assert with_owner(0) == with_owner(2) == [0, 320*6-1, 0, 1, 1, 1, 0, 0, 0, 0]
        assert transfers[0][1:] == transfers[2][1:] == [0, 0, 320*6-1, 0, 0, 0, 0, 0, 0]
        assert transfers[5][4] == 1  # Live RET to uncompiled text, unlike INT3.
        assert stats[1][6] == 0 and stats[1][7] > 0  # mismatched generation
        # Faulting accesses produce empty calls. Successful data refills
        # on this frame must retry, even when the first attempt retired work.
        assert stats[4][9] > 0 and stats[4][10] > 0
        refills = [int(line.split()[5]) for line in lines if line.startswith(b'FEX_COMPILE ')]
        if refills:
            assert stats[4][8] >= refills[4] - refills[3]
        assert stats[5][4] == 1 and stats[5][7] > 0  # uncompiled destination
        assert with_owner(6)[2:6] == [1, 1, 1, 1]  # redirected RET, then INT3


if __name__ == '__main__':
    for test in ['match', 'mismatch', 'cancelled']:
        env = {k:v for k,v in os.environ.items() if not k.startswith('PS5_')}
        proc = subprocess.run([sys.argv[1], test], env=env, input=IMAGE, check=True, stderr=subprocess.PIPE)
        admissions = [dict(x.split(b'=') for x in line.split()[1:])
                      for line in proc.stderr.splitlines() if line.startswith(b'ARM_PREPARE_DUE ')]
        if test in ('match', 'mismatch'):
            if (len(admissions) != 2 or int(admissions[0][b'matched']) or
                    int(admissions[1][b'matched']) != int(test == 'match') or
                    int(admissions[1][b'reads']) < 2):
                raise RuntimeError('bounded preparation accounting')
        elif any(int(item[b'matched']) for item in admissions):
            raise RuntimeError('unexpected session admission')
    baseline = check(1)
    for timed, explicit in [(0, False), (0, True), (1, True)]:
        if check(timed, explicit) != baseline:
            raise RuntimeError('primary launch settings changed native dispatch')
