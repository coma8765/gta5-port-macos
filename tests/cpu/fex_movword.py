"""Check each word operation independently of the PUSHFQ observer."""
from collections import Counter
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()

frames = {}
cases = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate frame {seq}")
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("MOVWORD_CASE "):
        _, seq, opcode, denied = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = opcode, int(denied)

if "FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 120, 2)):
    raise RuntimeError("missing continuous frontend or incomplete word cases")
counts = Counter(cases.values())
for opcode in "89 8b 39 3b 01 03 29 2b 21 23 31 33".split():
    faults = int(opcode in {"89", "01", "29", "21", "31"})
    if counts[opcode, 0] != 5 - faults or counts[opcode, 1] != faults:
        raise RuntimeError(f"incomplete coverage for 66 {opcode}")
for seq, (opcode, denied) in cases.items():
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    # Seed CMP retires even on a protected write. Only successful operations
    # retire the second instruction and reach the charged INT3 service.
    if calls < 1 or native != 2 - denied or fallback != denied or (not denied and charged != 3):
        raise RuntimeError(f"66 {opcode} frame {seq} {charged=} {native=} {calls=} {fallback=}")
    print(f"66 {opcode} frame {seq} {charged=} {native=} {fallback=}")
