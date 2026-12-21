"""Verify individual unary FP retirements and precise side exits."""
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
    elif line.startswith("ROOT_CASE "):
        _, seq, op, source, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = op, source, kind

if "FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 140, 2)):
    raise RuntimeError("missing continuous frontend or unary FP cases")
for op in ("VSQRTSS", "VSQRTSD", "VSQRTPS", "VSQRTPD", "VCVTDQ2PS"):
    for source in ("reg", "mem"):
        expected = Counter(native=1, mode=1)
        if source == "mem":
            expected.update(native=1, fault=1)
        if op != "VCVTDQ2PS":
            expected.update(unsafe=5)
        actual = Counter(kind for name, src, kind in cases.values() if (name, src) == (op, source))
        if actual != expected:
            raise RuntimeError(f"incomplete {op} {source} coverage {actual}")

for seq, (op, source, kind) in cases.items():
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    # ADD must retire exactly once across vector and memory refills.
    # INT3 is charged separately and is unreachable on a read fault.
    if (calls < 1 or native != 1 + (kind == "native") or
            (kind != "fault" and charged != 3) or
            (kind == "native" and fallback) or (kind == "fault" and fallback != 1)):
        raise RuntimeError(f"{op} {source} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{op} {source} {kind} frame {seq} {charged=} {native=} {fallback=}")
