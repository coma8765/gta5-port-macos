"""Require native near RET, integer extension and variable shift execution in addition to Unicorn differentials."""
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

# CMP and INT3 surround each profiled sequence. RET reaches MOV at the
# dynamic target. The variable shifts also consume flags in two SETcc.
expected = [3] * 4 + [2] * (3 * 6) + [4] * (6 * 2 * 2 * 11 * 2)
if "FEX_GUEST " not in result.stderr or set(frames) != set(range(2 * len(expected))):
    raise RuntimeError("missing continuous retshift frames")
for case, count in enumerate(expected):
    got = tuple(b-a for a, b in zip(frames[2*case], frames[2*case+1]))
    if got != (count + 1, count, 0):
        raise RuntimeError(f"case {case}: expected {count} native, saw {got}")
print(f"{len(expected)} RET, sign extension and variable shift differentials passed")
