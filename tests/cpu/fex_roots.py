"""Verify individual unary FP retirements and precise side exits."""
from collections import Counter
import json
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
declines = {}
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
    elif line.startswith("FEX_FALLBACK "):
        _, seq, payload = line.split(" ", 2)
        if seq != "total":
            declines[int(seq)] = Counter({name: cost[0] for name, cost in json.loads(payload).items()})

if "FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 168, 2)):
    raise RuntimeError("missing continuous frontend or unary FP cases")
for op in ("VSQRTSS", "VSQRTSD", "VSQRTPS", "VSQRTPD", "VCVTDQ2PS"):
    for source in ("reg", "mem"):
        expected = Counter(native=1, mode=1)
        if source == "mem":
            expected.update(native=1, fault=1)
            if op == "VSQRTSS":
                expected.update(native=2)  # signed zeros
        if op != "VCVTDQ2PS":
            expected.update(unsafe=5)
        actual = Counter(kind for name, src, kind in cases.values() if (name, src) == (op, source))
        if actual != expected:
            raise RuntimeError(f"incomplete {op} {source} coverage {actual}")
for source in ("high", "dst_merge", "merge_src", "dst_src", "all"):
    expected = Counter(native=3, unsafe=5) if source == "all" else Counter(native=1)
    actual = Counter(kind for name, src, kind in cases.values() if (name, src) == ("VSQRTSS", source))
    if actual != expected:
        raise RuntimeError(f"incomplete VSQRTSS {source} coverage {actual}")

for seq, (op, source, kind) in cases.items():
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    # ADD must retire exactly once across vector and memory refills.
    # INT3 is charged separately and is unreachable on a read fault.
    if (calls < 1 or native != 1 + (kind == "native") or
            (kind != "fault" and charged != 3) or
            fallback != (kind != "native")):
        raise RuntimeError(f"{op} {source} {kind} {charged=} {native=} {calls=} {fallback=}")
    if kind in ("unsafe", "mode"):
        reason = "normal.fp_input" if kind == "unsafe" else "normal.fp_mode"
        if declines[seq + 1] - declines[seq] != Counter({reason: 1}):
            raise RuntimeError(f"{op} {source} {kind} expected one {reason} exit")
    print(f"{op} {source} {kind} frame {seq} {charged=} {native=} {fallback=}")
