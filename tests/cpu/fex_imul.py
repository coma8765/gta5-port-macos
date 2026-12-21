"""Require native retirement of every signed multiply and sign-fill form."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
sys.stderr.write(result.stderr)
result.check_returncode()
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in rows:
            raise RuntimeError(f"duplicate frame {seq}")
        rows[seq] = charged, native, calls, fallback

forms = [f"IMUL {op} {kind}{bits}" for op in ("69", "6B", "0F AF")
         for bits in (32, 64) for kind in ("r", "m")] + ["CDQ", "CQO"]
if set(rows) != set(range(2 * len(forms))) or "FEX_GUEST " not in result.stderr:
    raise RuntimeError("missing checked FEX multiply profile")
for i, name in enumerate(forms):
    charged, native, calls, fallback = (b - a for a, b in zip(rows[2*i], rows[2*i + 1]))
    # Eight runs of CMP, tested operation, SETO, SETC and service INT3.
    if (charged, native, fallback) != (40, 32, 0) or calls < 8:
        raise RuntimeError(f"{name} {charged=} {native=} {calls=} {fallback=}")
    print(f"{name} native=8 fallback=0")
