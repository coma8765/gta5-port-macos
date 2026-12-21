"""Require native CMP and CMOVcc for every width and condition."""
import os
import subprocess
import sys

result = subprocess.run(
    [sys.argv[1]], stderr=subprocess.PIPE, text=True,
    env={**os.environ, "PS5_FEX_CONTINUOUS": "1", "PS5_FEX_MULTIBLOCK": "1",
         "PS5_FEX_AOT_CACHE": "", "PS5_FEX_PROFIT": "0"},
)
sys.stderr.write(result.stderr)
result.check_returncode()
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        sequence, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if sequence in rows:
            raise RuntimeError(f"duplicate profile frame {sequence}")
        rows[sequence] = charged, native, calls, fallback

conditions = "O NO B AE E NE BE A S NS P NP L GE LE G".split()
for group, width in enumerate((32, 64)):
    for cc, suffix in enumerate(conditions):
        name = f"CMOV{suffix} r{width},r{width}"
        frame = 2 * (16 * group + cc)
        if frame not in rows or frame + 1 not in rows:
            raise RuntimeError(f"{name} missing profile")
        delta = tuple(b - a for a, b in zip(rows[frame], rows[frame + 1]))
        # Four runs of CMP, CMOVcc, service INT3. Only INT3 is non-native.
        charged, native, calls, fallback = delta
        if (charged, native, fallback) != (12, 8, 0) or calls < 4:
            raise RuntimeError(f"{name} got {charged=} {native=} {calls=} {fallback=}")
        print(f"{name} 4/4 native with both outcomes")
