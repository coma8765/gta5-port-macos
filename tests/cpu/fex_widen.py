"""Each integer move and the flag seed must retire natively before INT3."""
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
frames, cases = {}, {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate frame {seq}")
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("WIDEN_CASE "):
        _, seq, name = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = name

expected = {f"{op}-{kind}{source}-{dest}" for kind in ("r", "m")
            for op, source in (("b6", 8), ("b7", 16), ("be", 8), ("bf", 16), ("63", 32))
            for dest in (32, 64)} | {"c6-r8-8", "c6-m8-8"}
counts = Counter(cases.values())
if counts != Counter({name: 4 for name in expected}) or set(cases) != set(range(0, 176, 2)):
    raise RuntimeError(f"incomplete widening coverage {counts}")
if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing checked FEX context")
for seq, name in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    if (charged, native, fallback) != (3, 2, 0) or calls < 1:
        raise RuntimeError(f"{name} frame {seq} {charged=} {native=} {calls=} {fallback=}")
for name in sorted(counts):
    print(f"{name} native={counts[name]} fallback=0")
