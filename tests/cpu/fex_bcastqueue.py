"""Isolate each broadcast or extension instruction and its following service trap."""
import os
import subprocess
import sys

result = subprocess.run(
    [sys.argv[1]], stderr=subprocess.PIPE, text=True,
    env={**os.environ, "PS5_FEX_CONTINUOUS": "1", "PS5_FEX_MULTIBLOCK": "1",
         "PS5_FEX_COVERAGE": "0", "PS5_FEX_AOT_CACHE": "", "PS5_FEX_PROFIT": "0"},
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
            raise RuntimeError(f"duplicate broadcast or extension frame {sequence}")
        rows[sequence] = charged, native, calls, fallback
if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address context")

forms = []
for op, width in (("VBROADCASTSS", 32), ("VPBROADCASTD", 32),
                  ("VPBROADCASTQ", 64), ("VPMOVZXWD", 64)):
    for dst in ("xmm", "ymm"):
        bits = 128 if op == "VPMOVZXWD" and dst == "ymm" else width
        forms.extend([(op, dst, "xmm"), (op, dst, f"m{bits}")])
forms.append(("VPMOVZXBD", "xmm", "m32"))
frame = 0
for op, dst, source in forms:
    memory = source.startswith("m")
    for variant in ("unaligned" if memory else "distinct", "page end" if memory else "high",
                    "fault" if memory else "alias"):
        name = f"{op} {dst},{source} {variant}"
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
    raise RuntimeError("unexpected broadcast profile frames")
