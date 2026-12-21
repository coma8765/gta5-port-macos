"""Prove instruction retirement for each accumulator width and input."""
from collections import Counter
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_PROFIT="0", PS5_FEX_COVERAGE="0", PS5_FEX_AOT_CACHE="")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if result.returncode == 77:
    sys.exit(77)
if result.returncode:
    sys.stderr.write(result.stderr)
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
    elif line.startswith("ACCUM_CASE "):
        _, seq, name, width = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = name, int(width)

expected = {(name, width): 8 for name in ("add", "or", "and", "sub", "xor", "cmp", "test")
            for width in (1, 2, 4, 8)}
expected["jne", 0] = 1
if Counter(cases.values()) != expected or set(cases) != set(range(0, 2 * sum(expected.values()), 2)):
    raise RuntimeError(f"incomplete accumulator coverage {Counter(cases.values())}")
for seq, family in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    if (charged, native, fallback) != (3, 2, 0) or calls < 1:
        raise RuntimeError(f"{family} frame {seq} {charged=} {native=} {calls=} {fallback=}")
for (name, width), count in expected.items():
    print(f"{name} width={width} native={count} fallback=0")
