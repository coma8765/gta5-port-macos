"""Require every register byte form to retire in the checked FEX frontend."""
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
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate byte frame {seq}")
        frames[seq] = charged, native, calls, fallback
if set(frames) != set(range(17)) or "FEX_GUEST " not in result.stderr:
    raise RuntimeError("missing byte forms or checked FEX context")
for seq in range(1, 17):
    # Each of ten cases executes MOV/CMP, the byte operation and MOV.
    # The final INT3 is a service, outside FEX's guest instruction count.
    delta = tuple(b - a for a, b in zip(frames[seq-1], frames[seq]))
    if delta != (50, 40, 10, 0):
        raise RuntimeError(f"byte form {seq} expected 40 native instructions without fallback, got {delta}")
