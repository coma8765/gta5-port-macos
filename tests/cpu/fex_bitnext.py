"""Check each register bit test and memory fallback probe against continuous FEX counters."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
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
    elif line.startswith("BIT_CASE "):
        _, seq, form, index = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate probe {seq}")
        cases[int(seq)] = form, int(index)

expected = {(f"{op}{width}{source}", i)
            for op in ("BT", "BTS", "BTR", "BTC")
            for width in (32, 64) for source in ("r", "i") for i in range(6)}
faults = {"negative", "positive", "memory", "locked"}
expected.update((name, 0) for name in faults)
if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
        set(cases) != set(range(0, 2 * len(expected), 2)) or
        set(frames) != set(range(2 * len(expected)))):
    raise RuntimeError("incomplete bit test coverage")

for seq, (form, index) in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    if form in faults:
        # Only ADD retires before the compatibility engine sees the fault.
        ok = (native, fallback) == (1, 1)
    else:
        # Native ADD, bit operation and SETB followed by charged INT3.
        ok = (charged, native, fallback) == (4, 3, 0)
    if not ok or calls < 1:
        raise RuntimeError(f"{form} {index=} {charged=} {native=} {calls=} {fallback=}")
    print(f"{form} {index=} {charged=} {native=} {fallback=}")
