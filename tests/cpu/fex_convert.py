"""Verify individual conversion retirements and precise side exits."""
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
    elif line.startswith("CONVERT_CASE "):
        _, seq, op, width, source, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = op, width, source, kind

if "FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 124, 2)):
    raise RuntimeError("missing continuous frontend or conversion cases")
counts = Counter(cases.values())
for op in ("VCVTSI2SS", "VCVTTSS2SI"):
    for width in ("32", "64"):
        for source in ("reg", "mem", "high", "sib"):
            if not counts[op, width, source, "native"]:
                raise RuntimeError(f"missing {op} {width} {source}")
        if op == "VCVTTSS2SI" and counts[op, width, "sib", "fault"] != 1:
            raise RuntimeError(f"missing base alias fault for {op} {width}")
        if counts[op, width, "mem", "fault"] != 1:
            raise RuntimeError(f"missing fault for {op} {width}")
if sum(n for (*_, kind), n in counts.items() if kind == "mode") != 2:
    raise RuntimeError("missing FP mode checks")

for seq, (op, width, source, kind) in cases.items():
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    # ADD must retire exactly once across vector and memory refills.
    # INT3 is charged separately and is unreachable on a read fault.
    if (calls < 1 or native != 1 + (kind == "native") or
            (kind != "fault" and charged != 3) or
            (kind == "native" and fallback) or (kind == "fault" and fallback != 1)):
        raise RuntimeError(f"{op} {width} {source} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{op} {width} {source} {kind} frame {seq} {charged=} {native=} {fallback=}")
