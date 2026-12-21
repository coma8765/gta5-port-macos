"""Verify in-page field access, boundary exits and exact guest accounting."""
import itertools
import os
import subprocess
import sys

expected = ("same last neighbor absent unaligned budget".split() * 6 +
            "split split_fault denied escalation downgrade restored base index".split())
modes = list(itertools.product("01", "01", "01", "0"))
for adjacent, live, budget, direct in modes + [("1", "1", "1", "1")]:
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_DIRECT_PAGE=direct, PS5_FEX_ADMIT="0",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1",
               PS5_FEX_RAM_INLINE="1", PS5_FEX_RAM_LIVE=live, PS5_FEX_RANGE_REUSE="1",
               PS5_FEX_BUDGETREG=budget, PS5_FEX_ADJACENT=adjacent, PS5_FEX_PROFIT="0",
               PS5_FEX_CHECKED_PLAN="", PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0")
    result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    lines = result.stderr.splitlines()
    if lines.count("FEX_ADJACENT 1") != int(adjacent):
        raise RuntimeError(f"wrong adjacent mode {adjacent=} {live=} {budget=}")
    if direct == "1":
        for name in ("RAM_INLINE", "RAM_LIVE"):
            count = [int(line.split()[1]) for line in lines if line.startswith(f"FEX_{name} ")]
            if len(count) != 1 or count[0] <= 0:
                raise RuntimeError(f"missing combined {name} sites {count}")
        pages = [line for line in lines if line.startswith("FEX_DIRECT_PAGE ")]
        if len(pages) != 1 or int(pages[0].split("data=")[1]) <= 0:
            raise RuntimeError(f"missing combined page sites {pages}")
    cases, frames = [], {}
    for line in lines:
        if line.startswith("ADJACENT_CASE "):
            _, seq, name, before = line.split()
            cases.append((int(seq), name, int(before)))
        if line.startswith("FEX_FRAME "):
            row = list(map(int, line.split()[1:]))
            if row[0] in frames:
                raise RuntimeError("duplicate profile frame")
            frames[row[0]] = row[1], row[2], row[19]
    if ([(seq, name) for seq, name, _ in cases] != [(2*i, name) for i, name in enumerate(expected)]
            or set(frames) != set(range(2*len(expected)))):
        raise RuntimeError("missing adjacent field probes")
    for seq, name, before in cases:
        charged, native, resumes = (b-a for a, b in zip(frames[seq], frames[seq+1]))
        if name in ("budget", "downgrade"):
            ok = (charged, native, resumes) == (before, before, 0)
        elif name in ("neighbor", "split"):
            ok = charged == before+2 and (native, resumes) in ((before+1, 0), (before, 1))
        elif name in ("same", "last", "unaligned", "restored"):
            ok = (charged, native, resumes) == (before+2, before+1, 0)
        else:
            ok = (charged, native, resumes) == (before+1, before, 1)
        if not ok:
            raise RuntimeError(f"{seq=} {name=} {adjacent=} {live=} {budget=} {charged=} {native=} {resumes=}")
