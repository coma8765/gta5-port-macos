"""Prove both MOV immediates and the 8B observer retired in FEX."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], env=env, text=True, stderr=subprocess.PIPE)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()
frames = {}
cases = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("MOVNEXT_CASE "):
        seq, reg, value = map(int, line.split()[1:])
        cases[seq] = reg, value
expected = {(reg, value) for reg in range(16) for value in (0, 32767, 32768, 65535)}
if ("FEX_GUEST " not in result.stderr or set(cases) != set(range(0,128,2)) or
        set(cases.values()) != expected):
    raise RuntimeError("incomplete word immediate coverage")
for seq, case in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    if (charged, native, calls, fallback) != (5, 4, 1, 0):
        raise RuntimeError(f"{case} {charged=} {native=} {calls=} {fallback=}")
