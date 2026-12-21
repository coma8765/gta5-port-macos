"""Check native retirement for each packed memory form and precise fault refunds."""
from collections import Counter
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

cases, frames = {}, {}
for line in run.stderr.splitlines():
    if line.startswith("PACKQUEUE_CASE "):
        seq, opcode, width, mode, fault = map(int, line.split()[1:])
        cases[seq] = opcode, width, mode, fault
    elif line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        frames[seq] = charged, native, calls, fallback

forms = {(op, w) for op in (0xfd, 0xdb, 0xeb, 0x75, 0x64, 0x66, 0x6c, 0x67) for w in (16, 32)}
forms.update({(0xd4, 32), (0xfe, 32), (0xfa, 32), (0x65, 16)})
if Counter(cases.values()) != Counter((op, w, a, f) for op, w in forms
                                      for a, f in ((0, 0), (1, 0), (1, 1), (2, 0), (2, 1))):
    raise RuntimeError("missing packed memory cases")
for seq, case in cases.items():
    fault = case[-1]
    charged, native, calls, fallback = (b-a for a, b in zip(frames[seq], frames[seq+1]))
    if native != 2 - fault or calls < 1 or fallback != fault or (not fault and charged != 3):
        raise RuntimeError(f"{seq=} {case=} {charged=} {native=} {calls=} {fallback=}")
