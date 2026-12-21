"""Ensure short budgets and both checkpoints retire exact native prefixes."""
import itertools
import os
import subprocess
import sys

expected = [n for size in (7, 63, 64, 80) for n in (1, size // 2, size - 1, size) for _ in range(3)]
for guards, budget, large in itertools.product(("0", "1"), repeat=3):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_ADMIT="1",
               PS5_FEX_FAST_GUARDS=guards, PS5_FEX_BUDGETREG=budget, PS5_FEX_LARGE_REGIONS=large,
               PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
    run = subprocess.run([sys.argv[1]], text=True, stderr=subprocess.PIPE, env=env)
    if run.returncode == 77:
        sys.exit(77)
    if run.returncode:
        sys.stderr.write(run.stderr)
        run.check_returncode()
    lines = run.stderr.splitlines()
    for name, enabled in (("ADMIT", "1"), ("FAST_GUARDS", guards), ("BUDGETREG", budget)):
        if (f"FEX_{name} 1" in lines) != (enabled == "1"):
            raise RuntimeError(f"wrong mode {name=} {enabled=}")
    frames, compiles = {}, {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            frames[seq] = charged, native, calls, fallback
        elif line.startswith("FEX_COMPILE "):
            seq, blocks, *_ = map(int, line.split()[1:])
            compiles[seq] = blocks
    # The first budget cut at 79 ADDs spans two translations by default.
    # Large regions should compile a single block, exercising the >64 fallback.
    cut = 2 * expected.index(79)
    if compiles[cut + 1] - compiles[cut] != 2 - int(large):
        raise RuntimeError(f"unexpected block count {large=}")
    for i, count in enumerate(expected):
        charged, native, calls, fallback = (b - a for a, b in zip(frames[2 * i], frames[2 * i + 1]))
        if (charged, native, fallback) != (count, count, 0) or not calls:
            raise RuntimeError(f"{guards=} {budget=} {i=} {count=} {charged=} {native=} {calls=} {fallback=}")
