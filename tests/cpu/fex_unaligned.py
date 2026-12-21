"""Require native checked moves and precise fallback for denied or split spans."""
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
    elif line.startswith("UNALIGNED_CASE "):
        _, seq, opcode, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = opcode, kind

stores = set("89-16 89-32 89-64 c7-32 c7-64".split())
loads = set("8b-16 8b-32 8b-64 63-64 b7-32 b7-64 bf-32 bf-64".split())
expected = {(op, kind) for op in stores | loads
            for kind in ("cold", "line", "edge", "aligned", "cross", "missing", "readonly", "restored")}
expected.update((op, "gpu") for op in loads)
if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
        set(cases) != set(range(0, 2 * len(expected), 2))):
    raise RuntimeError("missing unaligned coverage")
for seq, (op, kind) in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    fault = kind == "missing" or (op in stores and kind == "readonly")
    if fault or kind == "cross":
        # The seed CMP executes before the move side exit.
        ok = native == 1 and calls >= 1 and fallback == 1
    elif kind == "gpu":
        ok = charged == 3 and fallback == 1
    else:
        ok = (charged, native, fallback) == (3, 2, 0) and calls >= 1
    if not ok:
        raise RuntimeError(f"{op} {kind} frame {seq} {charged=} {native=} {calls=} {fallback=}")
for op in sorted(stores | loads):
    print(f"{op} unaligned differentials and native counts passed")
