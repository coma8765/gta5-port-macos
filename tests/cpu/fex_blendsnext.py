"""Isolate each blend instruction and its following service trap."""
import os
import subprocess
import sys

result = subprocess.run(
    [sys.argv[1]], stderr=subprocess.PIPE, text=True,
    env={**os.environ, "PS5_FEX_CONTINUOUS": "1", "PS5_FEX_MULTIBLOCK": "1",
         "PS5_FEX_PRIMARY": "0", "PS5_FEX_COVERAGE": "0", "PS5_FEX_AOT_CACHE": "", "PS5_FEX_PROFIT": "0"},
)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        sequence, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if sequence in rows:
            raise RuntimeError(f"duplicate blend frame {sequence}")
        rows[sequence] = charged, native, calls, fallback
if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address context")

forms = ("VBLENDVPS xmm", "VBLENDVPS ymm", "VBLENDVPD xmm", "VPBLENDVB xmm",
         "VBLENDPS xmm,xmm", "VBLENDPS ymm,ymm", "VBLENDPS xmm,m128", "VBLENDPS ymm,m256")
frame = 0
for name in forms:
    memory = ",m" in name
    for variant in range(7 if memory else 6):
        start, end = rows[frame], rows[frame + 1]
        frame += 2
        charged, native, calls, fallback = (b - a for a, b in zip(start, end))
        if variant == 6:
            if native or fallback != 1 or not calls:
                raise RuntimeError(f"{name} expected masked-out load fault, got {start} -> {end}")
        elif (charged, native, fallback) != (2, 1, 0) or calls < 1:
            raise RuntimeError(f"{name} {variant=} expected native blend plus INT3, got {start} -> {end}")
        print(f"{name} {variant=} {charged=} {native=} {calls=} {fallback=}")
if set(rows) != set(range(frame)):
    raise RuntimeError("unexpected blend profile frames")
