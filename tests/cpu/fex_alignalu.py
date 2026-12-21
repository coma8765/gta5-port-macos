"""Verify native ALU reads and exact retirement before split or faulting operands."""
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
    elif line.startswith("ALU_CASE "):
        _, seq, form, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = form, kind

forms = {f"{op}-{width}" for width in (16, 32, 64)
         for op in ("03", "23", "2b", "33", "39", "3b")}
forms.update(f"{op}-{width}" for width in (32, 64) for op in ("0b", "85", "81", "83"))
expected = {(form, kind) for form in forms
            for kind in ("odd", "line", "edge", "aligned", "split", "fault", "readonly")}
if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
        set(cases) != set(range(0, 2 * len(expected), 2))):
    raise RuntimeError("incomplete ALU coverage")

for seq, (form, kind) in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    # ADD edx,1 must retire once. INT3 belongs to the service adapter.
    if kind in ("split", "fault"):
        ok = native == 1 and fallback == 1 and (kind == "fault" or charged == 3)
    else:
        ok = (charged, native, fallback) == (3, 2, 0)
    if not ok or calls < 1:
        raise RuntimeError(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
