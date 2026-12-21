"""Require native retirement for each scalar move and a precise exit on faults."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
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
    elif line.startswith("MOVE_CASE "):
        _, seq, name, variant, first = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = name, variant, int(first)

memory = "sd10 ss10 sd11 ss11 d6e d7e q6e q7e qf3 qd6".split()
registers = "ss10r sd10r ss11r sd11r qf3r qd6r qgpr".split()
expected = {(op, kind, 0) for op in memory for kind in ("normal", "sib", "edge", "missing")}
expected.update((op, "denied", 0) for op in "sd11 ss11 d7e q7e qd6".split())
expected.update((op, kind, 0) for op in registers for kind in ("normal", "high"))
expected.update((op, "alias", 0) for op in registers if op != "qgpr")
for op in "sd10 ss10 sd11 ss11 d6e q6e".split():
    expected.update((op, "split", i) for i in range(1, 9 if op == "q6e" else 8))

if "FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 2 * len(expected), 2)):
    raise RuntimeError("missing continuous frontend or incomplete scalar move cases")
if set(cases.values()) != expected:
    raise RuntimeError(f"missing cases {expected.difference(cases.values())}")
for seq, (name, variant, first) in cases.items():
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    # ADD always retires. Only successful moves reach the charged INT3.
    failed = int(variant in {"missing", "denied"})
    evidence = f"{name} {variant} {first=} {seq=} {charged=} {native=} {calls=} {fallback=}"
    if calls < 1 or native != 2 - failed or fallback != failed or (not failed and charged != 3):
        raise RuntimeError(evidence)
    print(evidence)
