"""Require native split MOV retirement and fallback on unsafe code pages."""
from collections import Counter
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], env=env, text=True, stderr=subprocess.PIPE)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()
frames = {}
cases = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("SPLIT_CASE "):
        _, seq, kind = line.split()
        cases[int(seq)] = kind
expected = Counter(service=25, budget=25, stop=25, rip=6, rewrite=2, data_fault=1,
                   nonmov=1, mutable=1, fetch_fault=2)
if ("FEX_GUEST " not in result.stderr or Counter(cases.values()) != expected or
        set(cases) != set(range(0, 2 * sum(expected.values()), 2))):
    raise RuntimeError("incomplete split MOV coverage")
for seq, kind in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    admitted = kind in {"service", "budget", "stop", "rip", "rewrite"}
    if (calls < 1 or native != int(admitted) or fallback != int(not admitted) or
            (admitted and charged != 1 + (kind in {"service", "rip", "rewrite"}))):
        raise RuntimeError(f"{kind} frame {seq} {charged=} {native=} {calls=} {fallback=}")
