"""Require native CMP and memory CMOVcc for every width and condition."""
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
        name = f"CMOV{suffix} r{width},m{width}"
        for index in range(4):
            frame = 2 * (4 * (len(conditions) * group + cc) + index)
            if frame not in rows or frame + 1 not in rows:
                raise RuntimeError(f"{name} input {index} missing profile")
            # CMP and CMOV must both retire natively. INT3 is charged separately.
            charged, native, calls, fallback = (
                b - a for a, b in zip(rows[frame], rows[frame + 1])
            )
            if (charged, native, fallback) != (3, 2, 0) or calls < 1:
                raise RuntimeError(f"{name} input {index} {charged=} {native=} {calls=} {fallback=}")
        print(f"{name} 4/4 native with both outcomes")
