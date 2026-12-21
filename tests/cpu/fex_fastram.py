"""Verify native admission and refund of each rejected memory operation."""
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
        frames[seq] = native, fallback
expected = [(2, 0)] * 5 + [(1, 1)] * 3 + [(2, 1)] * 2 + [(1, 1), (2, 0)]
for i, want in enumerate(expected):
    got = tuple(b - a for a, b in zip(frames[2*i], frames[2*i+1]))
    if got != want:
        raise RuntimeError(f"case {i}: expected native/fallback {want}, saw {got}")
