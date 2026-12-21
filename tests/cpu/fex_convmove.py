"""Check native high-register VMOVSD and VCVTDQ2PS and exact guarded exits."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
run = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if run.returncode == 77:
    sys.exit(77)
if run.returncode:
    sys.stderr.write(run.stderr)
    run.check_returncode()
frames = {}
for line in run.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        frames[seq] = charged, native, calls, fallback
for i, case in enumerate(("sib", "edge", "fault", "distinct", "alias", "directed", "chain")):
    charged, native, calls, fallback = (b-a for a, b in zip(frames[2*i], frames[2*i+1]))
    refused = case in ("fault", "directed")
    if (native != 2 + (case == "chain") - refused or fallback != refused or calls < 1 or
            (case != "fault" and charged != 3 + (case == "chain"))):
        raise RuntimeError(f"{case} {charged=} {native=} {calls=} {fallback=}")
