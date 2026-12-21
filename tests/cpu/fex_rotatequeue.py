"""Require native execution of RORX and ANDN including checked memory sources."""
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

# Two widths and flag seeds. Seven ANDN operand forms with four
# masks, then six RORX forms with seven immediate counts.
cases = 2 * 2 * (7 * 4 + 6 * 7)
if "FEX_GUEST " not in result.stderr or set(frames) != set(range(2 * cases)):
    raise RuntimeError("missing RORX/ANDN profile frames")
for case in range(cases):
    delta = tuple(b-a for a, b in zip(frames[2*case], frames[2*case+1]))
    if delta != (3, 2, 0):  # CMP and RORX/ANDN native, INT3 charged separately
        raise RuntimeError(f"RORX/ANDN case {case}: unexpected charged, native and fallback counts {delta}")
print(f"{cases} native RORX/ANDN differential cases passed")
