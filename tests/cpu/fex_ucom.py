"""Isolate each V(U)COMIS comparison and its following service trap."""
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
            raise RuntimeError(f"duplicate compare frame {sequence}")
        rows[sequence] = charged, native, calls, fallback
if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address context")

frame = 0
for mnemonic in ("VUCOMISS", "VUCOMISD", "VCOMISS", "VCOMISD"):
    for source in ("xmm", "m64" if mnemonic.endswith("D") else "m32"):
        accepted = ["less", "signed zero", "infinity"]
        declined = ["quiet NaN", "signaling NaN", "subnormal", "FTZ"]
        if source != "xmm":
            declined.append("page fault")
        for case in accepted + declined:
            name = f"{mnemonic} xmm,{source} {case}"
            start, end = rows[frame], rows[frame + 1]
            frame += 2
            charged, native, calls, fallback = (b - a for a, b in zip(start, end))
            if case in accepted:
                if (charged, native, fallback) != (2, 1, 0) or calls < 1:
                    raise RuntimeError(f"{name} expected native compare, got {start} -> {end}")
            elif native or not fallback or (case != "page fault" and charged != 2):
                raise RuntimeError(f"{name} expected precise fallback, got {start} -> {end}")
            print(f"{name} {charged=} {native=} {calls=} {fallback=}")
