"""Check dirty TLB state and exact prefix refunds with both budget policies."""
import itertools
import os
import subprocess
import sys

names = "overflow borrow masked address cycle duplicate pressure vector".split()
for live, budget, literal in itertools.product("01", repeat=3):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_DIRECT_PAGE="0", PS5_FEX_ADMIT="0",
               PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1",
               PS5_FEX_RANGE_REUSE="1", PS5_FEX_RAM_INLINE="1", PS5_FEX_RAM_LIVE=live,
               PS5_FEX_BUDGETREG=budget, PS5_FEX_GUARDLIT=literal)
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env, timeout=60)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    lines = result.stderr.splitlines()
    for mode, value in (("BUDGETREG", budget), ("GUARDLIT", literal), ("FAST_GUARDS", "1")):
        if lines.count(f"FEX_{mode} 1") != int(value):
            raise RuntimeError(f"unexpected {mode} activation")
    sites = [int(s.split()[1]) for s in lines if s.startswith("FEX_RAM_LIVE ")]
    if (live == "1" and (len(sites) != 1 or sites[0] < 4)) or (live == "0" and any(sites)):
        raise RuntimeError(f"unexpected live translations {sites}, {live=}")
    cases, frames, resumes = {}, {}, {}
    for line in lines:
        if line.startswith("RAM_LIVE_CASE "):
            _, start, name, before, after = line.split()
            cases[int(start)] = name, int(before), int(after)
        if line.startswith("FEX_FRAME "):
            row = list(map(int, line.split()[1:]))
            seq, charged, native, calls, _, fallback = row[:6]
            resumes[seq] = row[19]
            if seq in frames:
                raise RuntimeError(f"duplicate frame {seq}")
            frames[seq] = charged, native, fallback
    if [cases[8*i][0] for i in range(len(names))] != names or len(cases) != len(names):
        raise RuntimeError("missing RAM live cases")
    if set(frames) != set(range(8 * len(cases))):
        raise RuntimeError("missing RAM live profiles")
    for start, (name, before, after) in cases.items():
        for mode in range(4):
            seq = start + 2 * mode
            delta = tuple(b - a for a, b in zip(frames[seq], frames[seq+1]))
            count = before + 1 + after
            ok = (delta == (count + 1, count, 0) if mode < 2 else
                  delta[1] == before if mode == 2 else delta == (before, before, 0))
            resumed = resumes[seq+1] - resumes[seq]
            if resumed != int(mode == 2):
                raise RuntimeError(f"{name=} {mode=} {resumed=}")
            if not ok:
                raise RuntimeError(f"{name=} {mode=} {live=} {budget=} {literal=} got {delta}")
    print(f"{live=} {budget=} {literal=} translated live sites={sum(sites)}")
