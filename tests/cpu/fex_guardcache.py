"""Require native retirement at every prefix cut in both transfer modes."""
import os
import subprocess
import sys

for banks in ("0", "1"):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1",
               PS5_FEX_BANKS=banks, PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0",
               PS5_FEX_PROFIT="0")
    run = subprocess.run([sys.argv[1]], text=True, stderr=subprocess.PIPE, env=env)
    if run.returncode == 77:
        sys.exit(77)
    if run.returncode:
        sys.stderr.write(run.stderr)
        run.check_returncode()
    cases, frames = {}, {}
    lines = run.stderr.splitlines()
    if "FEX_FAST_GUARDS 1" not in lines:
        raise RuntimeError("fast guards inactive")
    for line in lines:
        if line.startswith("GUARD_CASE "):
            seq, count = map(int, line.split()[1:])
            cases[seq] = count
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            frames[seq] = charged, native, calls, fallback
    expected = [i for size in (7, 4, 4, 4, 5, 6) for i in range(1, size + 1) for _ in range(3)]
    if cases != {2 * j: n for j, n in enumerate(expected)}:
        raise RuntimeError("incomplete guard cases")
    for seq, count in cases.items():
        charged, native, calls, fallback = (b-a for a, b in zip(frames[seq], frames[seq+1]))
        if (charged, native, fallback) != (count, count, 0) or not calls:
            raise RuntimeError(f"{banks=} {seq=} {count=} {charged=} {native=} {calls=} {fallback=}")
