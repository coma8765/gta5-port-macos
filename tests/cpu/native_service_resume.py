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

    def delta(prefix):
        start, end = [list(map(int, line.split()[1:])) for line in compiled.stderr.splitlines()
                      if line.startswith(prefix)]
        return [b-a for a, b in zip(start, end, strict=True)]

    # Exclude the vector setup and dump. CALL, PLT, store and JMP share one
    # productive entry. The import and final stop each consume an INT3 charge.
    arm, fex = delta(b'ARM_NATIVE '), delta(b'FEX_FRAME ')
    if (arm[2:4] != [1, 4] or arm[7] or fex[1:4] != [6, 4, 0] or
            fex[7] != 1 or fex[19] or fex[22] != 2):
        raise RuntimeError(f'unexpected compiled service work {arm=} {fex=}')

for mode, lazy in [('0',1), ('1',0), ('verify',1), ('1',1)]:
    env = clean.copy()
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_EXPERIMENT_ARM_NATIVE='1',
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
