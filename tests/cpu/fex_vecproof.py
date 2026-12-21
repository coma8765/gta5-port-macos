"""Vector residency must not change checked retirement or observable state."""
import os
import subprocess
import sys


def run(enabled, hints, regions):
    env = dict(os.environ, PS5_FEX_PRIMARY="1", PS5_FEX_CONTINUOUS="1",
               PS5_FEX_MULTIBLOCK="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_COVERAGE="0",
               PS5_FEX_PROFIT="0", PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="",
               PS5_FEX_VECTOR_HINTS=hints, PS5_FEX_LARGE_REGIONS=regions,
               PS5_FEX_FP_HELPER="1", PS5_FEX_INLINE_DIVSS="1", PS5_FEX_VECTOR_PROOFS=enabled)
    p = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    frames, markers = {}, []
    for line in p.stderr.splitlines():
        if line.startswith("FEX_VECTOR_PROOFS "):
            markers.append(tuple(map(int, line.split()[1:])))
        if line.startswith("FEX_FRAME "):
            r = list(map(int, line.split()[1:]))
            if r[0] in frames:
                raise RuntimeError("duplicate vector proof frame")
            frames[r[0]] = r[1], r[2], r[19], r[21]
    if len(markers) != int(enabled) or any(len(m) != 2 or min(m) <= 0 for m in markers):
        raise RuntimeError(f"vector proof activation {enabled=} {markers=}")

    # Per interval: charged guest instructions, native, Unicorn resumes, helpers.
    # A service charges INT3, whereas a fault charges only the attempted read.
    intervals = []
    for _ in range(2):
        for i in range(1, 8):
            intervals.append(((i, i, 0, 0), (8-i, 7-i, 0, 0)))
    intervals.extend(((n+1, n, 0, 0),) for n in range(7, 0, -1))
    intervals.append(((5, 3, 1, 0),))  # FMA with sticky precision clear
    intervals.extend(((n+1, n, 0, 0),) for n in (4, 3, 4, 3))
    intervals.extend((((3, 2, 1, 0), (4, 3, 0, 0)), ((6, 5, 0, 0),)))
    intervals.extend((((3, 2, 0, 0),), ((3, 1, 1, 0),)))
    seq = 0
    for case, group in enumerate(intervals):
        for expected in group:
            actual = tuple(b-a for a, b in zip(frames[seq], frames[seq+1]))
            if actual != expected:
                raise RuntimeError(f"{case=} {seq=} {enabled=} {actual=} {expected=}")
            seq += 1
        seq += 1
    if set(frames) != set(range(seq)):
        raise RuntimeError("missing or extra vector proof frames")
    return frames


for hints, regions in (("0", "1"), ("1", "0")):
    if run("0", hints, regions) != run("1", hints, regions):
        raise RuntimeError("vector residency changed retirement")
