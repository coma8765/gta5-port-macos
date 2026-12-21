"""Compare checked prefix entry accounting across budget and guard modes."""
import itertools
import os
import subprocess
import sys


def run(budget, guards, fast):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_BANKS="0",
               PS5_FEX_MULTIBLOCK="1", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="",
               PS5_FEX_BUDGETREG=budget, PS5_FEX_FAST_GUARDS=guards, PS5_FEX_ENTRY_FAST=fast)
    result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    sys.stderr.write(result.stderr)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    lines = result.stderr.splitlines()
    for mode in ("PREFIX_POLLS", "BUDGETREG", "FAST_GUARDS", "ENTRY_FAST"):
        if lines.count(f"FEX_{mode} 1") != int(env[f"PS5_FEX_{mode}"]):
            raise RuntimeError(f"wrong mode {mode} for {budget=} {guards=} {fast=}")
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            # Charged, native, calls, fallback, entered blocks and chained entries.
            rows[seq] = tuple(values[i] for i in (0, 1, 2, 4, 28, 29))
    if set(rows) != set(range(5)):
        raise RuntimeError(f"missing frames {rows}")
    for n in (1, 2):
        delta = tuple(b - a for a, b in zip(rows[n - 1], rows[n]))
        if delta[:4] != (2101, 2100, 3, 0) or not delta[4] > delta[5] > 0:
            raise RuntimeError(f"{budget=} {guards=} {fast=} loop={n} unexpected counters {delta}")
    return rows


for budget, guards in itertools.product(("0", "1"), repeat=2):
    original = run(budget, guards, "0")
    compact = run(budget, guards, "1")
    if original != compact:
        raise RuntimeError(f"{budget=} {guards=} accounting changed {original=} {compact=}")
