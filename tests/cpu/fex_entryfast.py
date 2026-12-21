"""Compare checked prefix entry accounting across budget and guard modes."""
import itertools
import os
import subprocess
import sys


def run(budget, guards, fast, single, local):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_BANKS="0",
               PS5_FEX_MULTIBLOCK="1", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="",
               PS5_FEX_BUDGETREG=budget, PS5_FEX_FAST_GUARDS=guards, PS5_FEX_ENTRY_FAST=fast,
               PS5_FEX_SINGLE_ENTRY=single, PS5_FEX_ENTRY_LOCAL=local)
    result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    sys.stderr.write(result.stderr)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    lines = result.stderr.splitlines()
    for mode in ("PREFIX_POLLS", "BUDGETREG", "FAST_GUARDS", "ENTRY_FAST"):
        if lines.count(f"FEX_{mode} 1") != int(env[f"PS5_FEX_{mode}"]):
            raise RuntimeError(f"wrong mode {mode} for {budget=} {guards=} {fast=}")
    if lines.count("FEX_SINGLE_ENTRY 1") != int(fast == single == "1"):
        raise RuntimeError(f"wrong single-entry marker for {budget=} {guards=} {fast=} {single=}")
    if lines.count("FEX_ENTRY_LOCAL 1") != int(fast == local == "1"):
        raise RuntimeError(f"wrong entry counter mode for {budget=} {guards=} {fast=} {local=}")
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            if seq in rows:
                raise RuntimeError(f"duplicate frame {seq}")
            # Charged, native, calls, fallback, entered blocks and chained entries.
            rows[seq] = tuple(values[i] for i in (0, 1, 2, 4, 28, 29))
    if set(rows) != set(range(8)):
        raise RuntimeError(f"missing frames {rows}")
    for n in (1, 2):
        delta = tuple(b - a for a, b in zip(rows[n - 1], rows[n]))
        if delta[:4] != (2101, 2100, 3, 0) or not delta[4] > delta[5] > 0:
            raise RuntimeError(f"{budget=} {guards=} {fast=} loop={n} unexpected counters {delta}")
    for n in (5, 6):
        delta = tuple(b - a for a, b in zip(rows[n - 1], rows[n]))
        # CMP, JMP, eight taken JB blocks and the service. Each taken
        # branch must stay native across the single-instruction entries.
        if delta[:4] != (11, 10, 1, 0) or delta[4] < 9 or delta[5] < 8:
            raise RuntimeError(f"{budget=} {guards=} {fast=} {single=} chain={n} {delta=}")
    return rows


for budget, guards in itertools.product(("0", "1"), repeat=2):
    original = run(budget, guards, "0", "0", "0")
    for fast, single, local in itertools.product("01", repeat=3):
        if fast == single == local == "0":
            continue
        actual = run(budget, guards, fast, single, local)
        if actual != original:
            raise RuntimeError(f"{budget=} {guards=} {fast=} {single=} {local=} accounting changed {original=} {actual=}")
