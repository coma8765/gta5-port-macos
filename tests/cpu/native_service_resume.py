"""Check that the service continuation ran exactly on eligible native exits."""
import os
import re
import subprocess
import sys
from fex_regions_aot import IMAGE

clean = {k:v for k,v in os.environ.items() if not k.startswith('PS5_')}
compiled = subprocess.run([sys.argv[1], '--compiled'], env=clean, stderr=subprocess.PIPE)
if compiled.returncode != 77:  # A single-program build has no compiled scalar fixture.
    if compiled.returncode:
        sys.stderr.buffer.write(compiled.stderr)
    compiled.check_returncode()

    def rows(prefix):
        return [line.split()[1:] for line in compiled.stderr.splitlines() if line.startswith(prefix)]

    def delta(prefix, index):
        start, end = [list(map(int, row)) for row in rows(prefix)[index:index+2]]
        return [b-a for a, b in zip(start, end, strict=True)]

    # Snapshot each fixture before and after generated execution. A missing
    # continuation refills to the starting budget. Post-helper cancellation
    # leaves C3 pending and only the import INT3 charged. Both still record
    # one productive entry for CALL and PLT.
    for index, charges, traps in ((0, 4, 2), (2, 2, 2), (4, 2, 1)):
        arm, fex = delta(b'ARM_NATIVE ', index), delta(b'FEX_FRAME ', index)
        if (arm[2:4] != [1, charges] or arm[7] or fex[1:4] != [charges+traps, charges, 0] or
                fex[7] != 1 or fex[19] or fex[22] != traps):
            raise RuntimeError(f'unexpected compiled service work {index=} {arm=} {fex=}')
        if '--dispatch-stats' in sys.argv:
            stats = list(map(int, rows(b'ARM_DISPATCH ')[index+1]))
            trace = rows(b'ARM_DISPATCH_TRACE ')[index+1]
            if (stats[5:] != [0, 1, 0, 0, 0, 0] or trace != [b'2', b'OA'] or
                    delta(b'ARM_OWNER ', index)[1:] != [1, 0, 0]):
                raise RuntimeError(f'unexpected compiled service dispatch {index=} {stats=} {trace=}')

    scoped = subprocess.run([sys.argv[1], '--scoped'], env=clean, stderr=subprocess.PIPE)
    if scoped.returncode:
        sys.stderr.buffer.write(scoped.stderr[-4000:])
        scoped.check_returncode()
    loop, *cases = scoped.stderr.split(b'scoped case=')
    # Both owners run without the instruction guard and commit the same
    # returns. Compare register counts after the guest dump and final spill.
    def loop_rows(tag):
        return [list(map(int, line.split()[1:])) for line in loop.splitlines() if line.startswith(tag)]

    if loop_rows(b'ARM_SCOPED_RET ') != [[1, 0], [2, 1024], [3, 1024]] * 2:
        raise RuntimeError('unmatched scoped service loops')
    eager, lazy = loop_rows(b'ARM_BANKS ')[2::3]
    if (eager[5:] != [0, 0] or lazy[5] < 1024 or not lazy[6] or
            sum(lazy[1:3]) >= sum(eager[1:3]) or sum(lazy[3:5]) >= sum(eager[3:5])):
        raise RuntimeError(f'expected fewer register transfers {eager=} {lazy=}')
    before, after = loop_rows(b'FEX_FRAME ')[2::3]
    if not before[1] or before[1:4] != after[1:4] or before[22:24] != after[22:24]:
        raise RuntimeError('scoped bank changed guest work')

    if len(cases) != 12:
        raise RuntimeError('missing scoped return scenarios')
    for case, log in enumerate(cases):
        def counters(tag):
            return [list(map(int, line.split()[1:])) for line in log.splitlines() if line.startswith(tag)]

        # Each case runs without and with an offer. Only the unchanged
        # main, worker or resident return may commit, and only once.
        if counters(b'ARM_SCOPED_RET ') != [[1, 0], [2, 0], [1, 0], [2, int(case in (0, 1, 10, 11))]]:
            raise RuntimeError(f'wrong scoped return admission {case=}')
        if case >= 2:
            continue
        for offered in (0, 1):
            def change(tag):
                a, b = counters(tag)[2*offered:2*offered+2]
                return [y-x for x, y in zip(a, b, strict=True)]

            # A colliding data page forces one refill before guard 3.
            reference = 1 - offered
            refills = case * reference
            attempts = reference + refills
            arm, fex = change(b'ARM_NATIVE '), change(b'FEX_FRAME ')
            owner = change(b'ARM_OWNER ')
            # One C3, two generated instructions and one INT3. Neither
            # the checked miss nor the reference C3 is another service.
            if (arm[2:4] != [1, 2] or arm[7] or fex[1:3] != [4, 2] or
                    fex[7] != 1 or fex[19] != reference or fex[22:24] != [1, offered] or
                    owner[1:] != [1 + reference, 0, reference]):
                raise RuntimeError(f'wrong scoped return accounting {offered=} {arm=} {fex=} {owner=}')
            if (fex[3] != attempts or change(b'ARM_STUB_RET ')[1:] != [attempts, reference] or
                    (counters(b'FEX_COMPILE ') and change(b'FEX_COMPILE ')[4] != refills)):
                raise RuntimeError(f'wrong checked attempts or refills {offered=}')
        sites = [row for row in counters(b'ARM_CALLSITE ') if row[0] == 2]
        if sites != [[2, 0x70000001, 1 + case, 1 + case, 0, 0]]:
            raise RuntimeError('unexpected empty attempts at the uncompiled RET')

for mode, lazy in [('0',1), ('1',0), ('verify',1), ('1',1)]:
    env = clean.copy()
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1',
               PS5_FEX_LAZY_STATE=str(lazy), PS5_EXPERIMENT_ARM_SERVICE_RESUME=mode,
               PS5_FEX_TIMING='0' if mode == '1' else '1')
    p = subprocess.run([sys.argv[1]], env=env, input=IMAGE, capture_output=True)
    if p.returncode:
        sys.stderr.buffer.write(p.stderr[-2500:])
        p.check_returncode()
    rows = [tuple(map(int, row)) for row in re.findall(
        rb'^ARM_RESUME_CONTROLS offered=(\d+) resumed=(\d+) verified=(\d+) mxcsr=(\d+)$',
        p.stderr, re.M)]
    if mode == '0':
        if rows:
            raise RuntimeError('unexpected activation')
        continue
    if len(rows) != 25:
        raise RuntimeError(f'missing resume reports {rows}')
    for k, (offered, resumed, verified, mxcsr) in enumerate(rows):
        # The unchanged owner may change other registers, the target
        # word, or the code bytes. Fallbacks and stops can use the
        # validated control word before any generated FP check.
        hit = int(lazy and k in (0,1,3,4,5,6,16,19,20,21))
        # Case 3 changes ADD to SUB. Text validation now rejects the
        # compiled program before a generated block can consume MXCSR.
        uses_fp_control = hit and k in (0,1,16,19,20)
        if (resumed != hit or verified != hit * (mode == 'verify') or
                mxcsr != uses_fp_control or offered < hit or (not lazy and offered)):
            raise RuntimeError(f'{mode=} {lazy=} case {k} activation {rows[k]}')
