"""Check that the service continuation ran exactly on eligible native exits."""
import os
import re
import subprocess
import sys
from fex_regions_aot import IMAGE

clean = {k:v for k,v in os.environ.items() if not k.startswith('PS5_')}
compiled = subprocess.run([sys.argv[1], '--compiled'], env=clean)
if compiled.returncode != 77:  # This build uses the single-program fixture
    compiled.check_returncode()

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
