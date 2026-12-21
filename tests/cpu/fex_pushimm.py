"""Require native execution of checked PUSH imm8 and imm32 at both stack alignments."""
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

cases = 9 * 2
if "FEX_GUEST " not in result.stderr or set(frames) != set(range(2 * cases)):
    raise RuntimeError("missing PUSH immediate profile frames")
for case in range(cases):
    delta = tuple(b-a for a, b in zip(frames[2*case], frames[2*case+1]))
    if delta != (3, 2, 0):  # CMP and PUSH native, INT3 charged separately
        raise RuntimeError(f"PUSH case {case}: unexpected charged, native and fallback counts {delta}")
print(f"{cases} native PUSH immediate differential cases passed")
