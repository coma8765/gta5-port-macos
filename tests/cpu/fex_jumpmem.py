"""Require checked cross-module memory jumps and a warm page proof."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_JUMPMEM="1", PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
run = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if run.returncode == 77:
    sys.exit(77)
if run.returncode:
    sys.stderr.write(run.stderr)
    run.check_returncode()

frames = {}
for line in run.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        row = list(map(int, line.split()[1:]))
        frames[row[0]] = row[1], row[2], row[3], row[19], row[23]
if set(frames) != set(range(46)):
    raise RuntimeError("incomplete jump samples")
for case in range(23):
    charged, native, calls, fallback, host_jumps = (b-a for a, b in zip(frames[2*case], frames[2*case+1]))
    if case in (4, 11, 18):
        if not fallback or native != 1:
            raise RuntimeError(f"mutable destination bypassed Unicorn {case=}")
    elif (charged, native + host_jumps, fallback) != (4, 3, 0):
        raise RuntimeError(f"{case=} {charged=} {native=} {fallback=}")
    elif case in (1, 8, 15, 22) and (calls != 1 or host_jumps):
        raise RuntimeError(f"expected warm target in one FEX dispatch {case=} {calls=}")
