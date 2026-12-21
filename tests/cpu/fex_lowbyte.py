"""Require every lowbyte form to retire in the checked FEX frontend."""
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
            raise RuntimeError(f"duplicate lowbyte frame {seq}")
        frames[seq] = charged, native, calls, fallback
forms = ("MOV-88", "MOV-8A", "MOV-B0-B7", "OR-80", "AND-80", "XOR-80",
         "TEST8", "TEST16", "TEST32", "TEST64")
if set(frames) != set(range(len(forms) + 1)) or "FEX_GUEST " not in result.stderr:
    raise RuntimeError("missing lowbyte forms or checked FEX context")
for seq, name in enumerate(forms, 1):
    # Each case retires MOV, CMP, the target instruction and MOV, then a service INT3.
    delta = tuple(b - a for a, b in zip(frames[seq - 1], frames[seq]))
    if delta != (70, 56, 14, 0):
        raise RuntimeError(f"{name} expected 56 native instructions without fallback, got {delta}")
    print(f"{name} native=14 fallback=0")
