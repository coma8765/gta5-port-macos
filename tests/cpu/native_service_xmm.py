"""Check pending vector ownership and compare saved states with pinned Unicorn."""
import json
import os
import re
import subprocess
import sys
from fex_regions_aot import IMAGE


for arm, lazy, banks, timing in ((0,1,1,1), (1,0,1,1), (1,1,1,1), (1,1,0,1), (1,1,1,0)):
    env = {k:v for k,v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_EXPERIMENT_ARM_NATIVE=str(arm),
               PS5_FEX_LAZY_STATE=str(lazy), PS5_FEX_BANKS=str(banks), PS5_FEX_TIMING=str(timing))
    p = subprocess.run([sys.argv[1]], env=env, input=IMAGE, capture_output=True)
    if p.returncode:
        sys.stderr.buffer.write(p.stderr)
        p.check_returncode()
    stats = re.findall(rb'^ARM_SERVICE_XMM reads=(\d+) writes=(\d+) missing=(\d+)$', p.stderr, re.M)
    frames = [line.split() for line in p.stderr.splitlines() if line.startswith(b'ARM_NATIVE ')]
    totals = [json.loads(line[10:]) for line in p.stderr.splitlines() if line.startswith(b'FEX_STATS ')]
    assert len(totals) == 1 and totals[0]['fallback_instructions'] > 0
    if arm:
        assert len(frames) == 1 and list(map(int, frames[0][3:5])) == [2, 4]
    else:
        assert not frames
    if arm and lazy and timing:
        assert len(stats) == 1
        reads, writes, missing = map(int, stats[0])
        assert reads >= 8 and writes >= 2
        assert (writes == 3 and not missing) if banks else (writes == 2 and missing > 0)
    else:
        assert not stats
    # Compare identical unary calls with only the ARM register shortcut changed.
    # This includes a switch to a different guest between argument and result.
    unary = []
    for enabled in ('0', '1'):
        q = subprocess.run([sys.argv[1], '--unary'],
                           env=dict(env, PS5_EXPERIMENT_ARM_SCALAR_ABI=enabled),
                           input=IMAGE, capture_output=True)
        if q.returncode:
            sys.stderr.buffer.write(q.stderr)
            q.check_returncode()
        unary.append(re.findall(rb'^ARM_SERVICE_XMM reads=(\d+) writes=(\d+) missing=(\d+)$',
                                q.stderr, re.M))
    if arm and lazy and banks and timing:
        (before,), (after,) = unary
        # Two successful calls save two reads each. A separate read precedes
        # re-entry, then three rejected inputs skip the result altogether.
        assert int(before[0]) - int(after[0]) == 8, unary
        assert before[1:] == after[1:], unary
    elif not (arm and lazy and timing):
        assert unary == [[], []]
    # Same state, references and budget stops with a deadline-free request.
    # Only the detailed native run emits the per-frame clock accounting.
    p = subprocess.run([sys.argv[1], '--clockless'], env=env, input=IMAGE, capture_output=True)
    if p.returncode:
        sys.stderr.buffer.write(p.stderr)
        p.check_returncode()
    def clocks(tag):
        return [list(map(int, l.split()[1:])) for l in p.stderr.splitlines() if l.startswith(tag)]
    checked, due = clocks(b'ARM_DEADLINE '), clocks(b'ARM_DUE ')
    if arm and timing:
        assert len(checked) == len(due) == 2
        assert checked[0][:2] == due[0][:2] == [1, 0], (checked, due)
        assert checked[0][2] > 0 and due[0][2] > 0
        assert checked[1] == [2, 1, 0] and due[1] == [2, 0, 0]
        assert re.search(rb'^FEX_DEADLINE_500X interval=512000 polls=0 skipped=\d+$', p.stderr, re.M)
    else:
        assert not checked and not due
    if arm:
        p = subprocess.run([sys.argv[1], '--flags'], env=env, input=IMAGE, capture_output=True)
        if p.returncode:
            sys.stderr.buffer.write(p.stderr)
            p.check_returncode()
        rows = [list(map(int, l.split()[1:])) for l in p.stderr.splitlines() if l.startswith(b'ARM_NATIVE ')]
        assert [r[0] for r in rows] == [1, 2, 3, 4, 5]
        assert all(not r[6] for r in rows)
        # Per seed the full-budget and overflow calls each retire
        # ADD and RET. An interior stop and a short budget use FEX.
        assert [r[3] for r in rows] == [16, 17, 23, 25, 28], rows
        assert rows[2][3] == rows[1][3]+6 and rows[2][7] == rows[1][7]+3
        # The jump chains through MOV and RET. Falling straight into
        # the native CALL after SUB executes exactly one JIT instruction.
        assert rows[3][7] == rows[2][7]+4 and rows[4][7] == rows[3][7]+1, rows
