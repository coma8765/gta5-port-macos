"""Require the seed CMP and each individual word operation to retire in FEX."""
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
lines = result.stderr.splitlines()
if not any(line.startswith("FEX_GUEST ") for line in lines):
    raise RuntimeError("missing guest-address FEX context")

frames = {}
cases = {}
for line in lines:
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate frame {seq}")
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("WORD_CASE "):
        _, seq, name = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = name

counts = Counter(cases.values())
if len(counts) != 14 or set(counts.values()) != {6} or set(cases) != set(range(0, 168, 2)):
    raise RuntimeError(f"incomplete word coverage {counts}")
for seq, name in cases.items():
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    if (charged, native, fallback) != (3, 2, 0) or calls < 1:
        raise RuntimeError(f"{name} frame {seq} {charged=} {native=} {calls=} {fallback=}")
for name, count in counts.items():
    print(f"{name} native={count} fallback=0")
