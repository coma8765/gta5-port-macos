"""Require native ADC/SBB retirement and exact fault-prefix accounting."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if result.returncode == 77:
    sys.exit(77)
if result.returncode:
    sys.stderr.write(result.stderr)
    result.check_returncode()

frames = {}
cases = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate frame {seq}")
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("CARRY_CASE "):
        _, seq, opcode, width, kind, cf = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = int(opcode, 16), int(width), kind, int(cf)

expected = {(base + (width != 1), width, kind, cf)
            for base in (0x10, 0x12, 0x18, 0x1a)
            for width in (1, 4, 8)
            for kind in ("reg", "alias", "rex", "reverse", "borrow", "odd", "edge", "sib", "readonly", "missing")
            for cf in (0, 1)}
if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
        set(cases) != set(range(0, 2 * len(expected), 2))):
    raise RuntimeError("incomplete ADC/SBB coverage")

for seq, (op, width, kind, cf) in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    if kind == "missing" or (kind == "readonly" and not (op & 2)):
        # Only the ADD/SUB producing CF retires before a checked fault.
        ok = (native, fallback) == (1, 1)
    else:
        ok = (charged, native, fallback) == (3, 2, 0)
    form = f"{op:02x}-{width * 8} {kind} {cf=}"
    if not ok or calls < 1:
        raise RuntimeError(f"{form} {charged=} {native=} {calls=} {fallback=}")
    print(f"{form} {charged=} {native=} {calls=} {fallback=}")
