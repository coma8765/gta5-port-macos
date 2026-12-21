"""Isolate each packed arithmetic instruction and its following service trap."""
import os
import subprocess
import sys

result = subprocess.run(
    [sys.argv[1]], stderr=subprocess.PIPE, text=True,
    env={**os.environ, "PS5_FEX_CONTINUOUS": "1", "PS5_FEX_MULTIBLOCK": "1",
         "PS5_FEX_AOT_CACHE": "", "PS5_FEX_PROFIT": "0"},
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
            raise RuntimeError(f"duplicate packed arithmetic frame {sequence}")
        rows[sequence] = charged, native, calls, fallback
if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address context")

frame = 0
for mnemonic in ("VADDPS", "VADDPD", "VSUBPS", "VSUBPD", "VMULPS", "VMULPD"):
    for source in ("xmm", "m128"):
        accepted = ["C5 distinct", "C4 page end" if source == "m128" else "C4 alias"]
        declined = ["last lane sNaN", "subnormal", "infinity", "large finite", "rounding", "FTZ"]
        if source == "m128":
            declined.append("page fault")
        for case in accepted + declined:
            name = f"{mnemonic} xmm,{source} {case}"
            start, end = rows[frame], rows[frame + 1]
            frame += 2
            charged, native, calls, fallback = (b - a for a, b in zip(start, end))
            if case in accepted:
                if (charged, native, fallback) != (2, 1, 0) or calls < 2:
                    raise RuntimeError(f"{name} expected native arithmetic, got {start} -> {end}")
            elif native or not fallback or (case != "page fault" and charged != 2):
                raise RuntimeError(f"{name} expected precise fallback, got {start} -> {end}")
            print(f"{name} {charged=} {native=} {calls=} {fallback=}")
if set(rows) != set(range(frame)):
    raise RuntimeError("unexpected packed arithmetic profile frames")
