"""Cold unaligned paths must preserve all alignpath retirements and emissions."""
import itertools
import os
import subprocess
import sys


def run(loads, stores, cold):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="", PS5_FEX_PRIMARY="0",
               PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0", PS5_FEX_ALIGN_TRACE="1",
               PS5_FEX_ALIGN_LOADS=str(loads), PS5_FEX_ALIGN_STORES=str(stores),
               PS5_FEX_COLD_UNALIGNED=str(cold))
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    lines = result.stderr.splitlines()
    wanted = {(op, width) for op, enabled in (("load", loads), ("store", stores))
              if enabled for width in (2, 4, 8)}
    if lines.count("FEX_COLD_UNALIGNED 1") != int(cold and bool(wanted)):
        raise RuntimeError(f"unexpected cold path activation {loads=} {stores=} {cold=}")
    emitted, cases, frames = set(), [], []
    for line in lines:
        if line.startswith("FEX_ALIGN_EMIT "):
            _, direction, width = line.split()
            emitted.add((direction, int(width)))
        if line.startswith("ALIGN_CASE "):
            cases.append(tuple(map(int, line.split()[1:])))
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            frames.append((seq, charged, native, calls, fallback))
    count = 4 * sum(width + 7 for width in (2, 4, 8))
    if emitted != wanted or len(cases) != count or len(frames) != 2 * count:
        raise RuntimeError(f"missing alignment probes {loads=} {stores=} {cold=}")
    return cases, frames


for load, store in itertools.product((0, 1), repeat=2):
    if run(load, store, 0) != run(load, store, 1):
        raise RuntimeError(f"cold lowering changed accounting {load=} {store=}")
