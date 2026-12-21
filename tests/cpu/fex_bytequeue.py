"""Require native byte ALU retirement and exact fault-prefix accounting."""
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
    elif line.startswith("BYTE_CASE "):
        _, seq, form, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = form, kind

forms = "00 02 08 0a 20 22 28 2a 30 32 38 3a".split()
expected = {(form, kind) for form in forms
            for kind in ("alias", "low", "high", "spl", "sib", "readonly", "missing")}
if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
        set(cases) != set(range(0, 2 * len(expected), 2))):
    raise RuntimeError("incomplete byte ALU coverage")

for seq, (form, kind) in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    write = form in {"00", "08", "20", "28", "30"}
    if kind == "missing" or (kind == "readonly" and write):
        # Only the preceding ADD retires before the checked fault exit.
        ok = (native, fallback) == (1, 1)
    else:
        ok = (charged, native, fallback) == (3, 2, 0)
    if not ok or calls < 1:
        raise RuntimeError(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
