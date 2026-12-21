"""Check precise guard and TLB exits with and without raw flag reconstruction."""
import os
import subprocess
import sys


def run(lazy, retain, pinned, live):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1",
               PS5_FEX_ADMIT="0", PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="",
               PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0", PS5_FEX_DIRECT_PAGE="0",
               PS5_FEX_RAM_INLINE="1", PS5_FEX_RAM_LIVE=live, PS5_FEX_GUARDLIT=pinned,
               PS5_FEX_BUDGETREG=pinned, PS5_FEX_RETAIN_FLAGS=retain, PS5_FEX_LAZY_FLAGS=lazy)
    p = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=20)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    cases, frames, sites = [], {}, []
    for line in p.stderr.splitlines():
        if line.startswith("FEX_LAZY_FLAGS "):
            sites.append(int(line.split()[1]))
        elif line.startswith("LAZY_CASE "):
            cases.append(tuple(map(int, line.split()[1:])))
        elif line.startswith("FEX_FRAME "):
            row = list(map(int, line.split()[1:]))
            if row[0] in frames:
                raise RuntimeError("duplicate frame")
            frames[row[0]] = row[1], row[2], row[19]
    if len(sites) != int(lazy) or any(n <= 0 for n in sites):
        raise RuntimeError(f"unexpected lazy flag translation count {lazy=} {sites=}")
    expected = [(n, m) for n in (1, 1, 1, 1, 2, 3, 2, 5) for m in range(5)]
    if cases != [(2*i, n, m) for i, (n, m) in enumerate(expected)] or set(frames) != set(range(80)):
        raise RuntimeError("missing flag cases or frames")
    for seq, n, mode in cases:
        delta = tuple(b-a for a, b in zip(frames[seq], frames[seq+1]))
        want = (n+4, n+3, 0) if not mode else (n+1, n, 1) if mode == 4 else (n, n, 0)
        if delta != want:
            raise RuntimeError(f"{lazy=} {seq=} {mode=} {delta=} {want=}")
    return frames


for args in (("0", "0", "0"), ("0", "1", "1"), ("1", "0", "1"), ("1", "1", "1")):
    if run("0", *args) != run("1", *args):
        raise RuntimeError(f"lazy flag reconstruction changed retirement {args}")
