"""Isolate each duplicate or shuffle instruction and its following service trap."""
import os
import subprocess
import sys

result = subprocess.run(
    [sys.argv[1]], stderr=subprocess.PIPE, text=True,
    env={**os.environ, "PS5_FEX_CONTINUOUS": "1", "PS5_FEX_MULTIBLOCK": "1",
         "PS5_FEX_PRIMARY": "1", "PS5_FEX_BANKS": "0", "PS5_FEX_COVERAGE": "0",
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
            raise RuntimeError(f"duplicate lane profile frame {sequence}")
        rows[sequence] = charged, native, calls, fallback
if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address context")

forms = []
for op in ("VMOVDDUP", "VMOVSLDUP", "VMOVSHDUP", "VPERMILPS", "VPERMILPD"):
    for dst in ("xmm", "ymm"):
        if dst == "ymm" and op in ("VMOVDDUP", "VMOVSLDUP"):
            continue
        bits = 64 if op == "VMOVDDUP" else 128 if dst == "xmm" else 256
        forms.extend([(op, dst, dst), (op, dst, f"m{bits}")])
frame = 0
for op, dst, source in forms:
    memory = source.startswith("m")
    for variant in ("unaligned" if memory else "distinct", "page end" if memory else "high",
                    "fault" if memory else "alias"):
        suffix = ",imm8" if op.startswith("VPERMIL") else ""
        name = f"{op} {dst},{source}{suffix} {variant}"
        start, end = rows[frame], rows[frame + 1]
        frame += 2
        charged, native, calls, fallback = (b - a for a, b in zip(start, end))
        # The sample contains only the vector op and the service trap.
        # A page fault must return the charge to the reference engine.
        if variant == "fault":
            if native or fallback != 1 or not calls:
                raise RuntimeError(f"{name} expected fallback, got {start} -> {end}")
        elif (charged, native, fallback) != (2, 1, 0) or calls < 1:
            raise RuntimeError(f"{name} expected native retirement, got {start} -> {end}")
        print(f"{name} {charged=} {native=} {calls=} {fallback=}")
if set(rows) != set(range(frame)):
    raise RuntimeError("unexpected lane profile frames")
