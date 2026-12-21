"""Require each delegated scalar arithmetic case to stay inside FEX."""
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
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in rows:
            raise RuntimeError(f"duplicate legacy FP frame {seq}")
        rows[seq] = charged, native, calls, fallback
if set(rows) != set(range(28)) or "FEX_GUEST " not in result.stderr:
    raise RuntimeError("incomplete checked legacy FP sample")
for i in range(14):
    # ADD, three loads, scalar arithmetic, three stores and one service.
    # At least one additional FEX invocation imports the MXCSR mode.
    charged, native, calls, fallback = (
        b - a for a, b in zip(rows[2*i], rows[2*i+1])
    )
    if (charged, native, fallback) != (9, 8, 0) or calls < 2:
        raise RuntimeError(f"legacy FP form {i} {charged=} {native=} {calls=} {fallback=}")
