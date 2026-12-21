"""Differential retirement and activation for deeper proofs and descending loads."""
import os
import re
import subprocess
import sys

# Charged instructions, native retirements, dispatches with fallback. The last
# three probes resume the same store after a budget cut and permission change.
expected = [
    (8, 7, 0), (5, 4, 0), (5, 4, 0), (5, 4, 0), (5, 4, 0), (4, 3, 0), (6, 5, 0),
    (3, 2, 1), (5, 4, 1), (5, 4, 1), (4, 3, 1), (3, 2, 1), (4, 3, 0),
    (4, 2, 1), (5, 4, 0), (3, 3, 0), (1, 0, 1), (2, 1, 0),
]


def run(enabled, direct, reuse, adjacent):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="", PS5_FEX_ADMIT="0",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1",
               PS5_FEX_PROFIT="0", PS5_FEX_COVERAGE="0", PS5_FEX_RAM_INLINE="1",
               PS5_FEX_RAM_LIVE="1", PS5_FEX_RANGE_REUSE=str(reuse),
               PS5_FEX_ADJACENT=str(adjacent), PS5_FEX_DIRECT_PAGE=str(direct),
               PS5_FEX_VALIDATED_RANGE=str(enabled))
    result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    frames = {}
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            row = list(map(int, line.split()[1:]))
            seq, charged, native, _, _, fallback = row[:6]
            if seq in frames:
                raise RuntimeError(f"duplicate frame {seq}")
            frames[seq] = charged, native, fallback, row[19]
    if set(frames) != set(range(2 * len(expected))):
        raise RuntimeError("missing range profiles")
    for i, wanted in enumerate(expected):
        delta = tuple(b-a for a, b in zip(frames[2*i], frames[2*i+1]))
        # Each affected dispatch makes exactly one fallback call.
        if delta != (*wanted, wanted[2]):
            raise RuntimeError(f"{i=} {enabled=} {direct=} {reuse=} {adjacent=} {delta=} {wanted=}")
    mirrors = re.findall(r"^FEX_DIRECT_PAGE stack=(\d+) data=(\d+)$", result.stderr, re.M)
    if len(mirrors) != direct or any(not int(n) for pair in mirrors for n in pair):
        raise RuntimeError(f"unexpected page probes {direct=} {mirrors=}")
    for name, active in (("RAM_INLINE", True), ("RAM_LIVE", True), ("VALIDATED_RANGE", enabled)):
        counts = re.findall(rf"^FEX_{name} (\d+)$", result.stderr, re.M)
        if (active and (len(counts) != 1 or not int(counts[0]))) or (not active and counts):
            raise RuntimeError(f"unexpected {name} sites {counts=} {enabled=} {direct=} {reuse=} {adjacent=}")
    print(f"{enabled=} {direct=} {reuse=} {adjacent=} validated sites={sum(map(int, counts))}")


for page in (0, 1):
    for structural, fields in ((1, 0), (0, 1), (1, 1)):
        for mode in (0, 1):
            run(mode, page, structural, fields)
