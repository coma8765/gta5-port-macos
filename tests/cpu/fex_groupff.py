"""Require actual native FF execution in addition to Unicorn differentials."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if result.returncode == 77:
    sys.exit(77)
if result.returncode:
    sys.stderr.write(result.stderr)
    result.check_returncode()

frames = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        frames[seq] = charged, native, fallback
# CMP, FF, optional POP or RET, then a charged INT3.
for i in range(14):
    got = tuple(b - a for a, b in zip(frames[2*i], frames[2*i+1]))
    want = (4, 3, 0) if i < 7 else (3, 2, 0)
    if got != want:
        raise RuntimeError(f"case {i}: expected charged/native/fallback {want}, saw {got}")
