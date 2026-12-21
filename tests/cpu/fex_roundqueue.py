"""Verify individual VROUND retirements and precise side exits."""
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
    elif line.startswith("ROUND_CASE "):
        _, seq, op, source, kind, imm = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = op, source, kind, int(imm)
    elif line.startswith("FEX_FALLBACK "):
        _, seq, payload = line.split(" ", 2)
        if seq != "total":
            declines[int(seq)] = Counter({name: cost[0] for name, cost in json.loads(payload).items()})

if "FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 368, 2)):
    raise RuntimeError("missing continuous frontend or VROUND cases")
for op in ("VROUNDSS", "VROUNDSD", "VROUNDPS", "VROUNDPD"):
    for source in ("reg", "mem"):
        expected = Counter(("native", imm) for imm in range(16))
        expected.update({("zero", 0): 1, ("mode", 4): 1, ("unsafe", 8): 4})
        expected[("alias", 3) if source == "reg" else ("fault", 0)] = 1
        actual = Counter((kind, imm) for name, src, kind, imm in cases.values() if (name, src) == (op, source))
        if actual != expected:
            raise RuntimeError(f"incomplete {op} {source} coverage {actual}")

for seq, (op, source, kind, imm) in cases.items():
    accepted = kind in ("native", "zero", "alias")
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    # ADD must retire exactly once across vector and memory refills.
    # INT3 is charged separately and is unreachable on a read fault.
    if (calls < 1 or native != 1 + accepted or
            (kind != "fault" and charged != 3) or
            fallback != (not accepted)):
        raise RuntimeError(f"{op} {source} {kind} {imm=} {charged=} {native=} {calls=} {fallback=}")
    if kind in ("unsafe", "mode"):
        reason = "normal.fp_input" if kind == "unsafe" else "normal.fp_mode"
        if declines[seq + 1] - declines[seq] != Counter({reason: 1}):
            raise RuntimeError(f"{op} {source} {kind} {imm=} expected one {reason} exit")
    print(f"{op} {source} {kind} {imm=} frame {seq} {charged=} {native=} {fallback=}")
