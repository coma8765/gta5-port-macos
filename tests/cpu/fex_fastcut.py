"""Compare exact interior cuts with and without independent frame loads."""
import itertools
import os
import subprocess
import sys


def run(budget, literal, entry, fast, prefix="1", guards="1"):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_BANKS="0",
               PS5_FEX_MULTIBLOCK="1", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_PREFIX_POLLS=prefix, PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="",
               PS5_FEX_BUDGETREG=budget, PS5_FEX_FAST_GUARDS=guards, PS5_FEX_ENTRY_FAST=entry,
               PS5_FEX_GUARDLIT=literal, PS5_FEX_FASTCUT=fast)
    result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    sys.stderr.write(result.stderr)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    lines = result.stderr.splitlines()
    for mode in ("PREFIX_POLLS", "BUDGETREG", "FAST_GUARDS", "ENTRY_FAST", "GUARDLIT", "FASTCUT"):
        expected = int(env[f"PS5_FEX_{mode}"])
        if mode == "FASTCUT" and guards == "0":
            expected = 0
        if lines.count(f"FEX_{mode} 1") != expected:
            raise RuntimeError(f"wrong mode {mode} for {budget=} {literal=} {entry=} {fast=}")
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            # Charged, native, calls, fallback, entered blocks and chained entries.
            rows[seq] = tuple(values[i] for i in (0, 1, 2, 4, 28, 29))
    if set(rows) != set(range(6)):
        raise RuntimeError(f"missing frames {rows}")
    for n in (1, 2):
        delta = tuple(b - a for a, b in zip(rows[n - 1], rows[n]))
        if delta[:4] != (2101, 2100, 3, 0) or not delta[4] > delta[5] > 0:
            raise RuntimeError(f"{budget=} {literal=} {entry=} {fast=} loop={n} unexpected counters {delta}")
    # Each cut retires i instructions three times, then all eight and INT3.
    delta = tuple(b - a for a, b in zip(rows[4], rows[5]))
    if delta[:2] != (180, 172) or delta[3] or not delta[2]:
        raise RuntimeError(f"snapshot/CFG cuts lost native work {delta}")
    return rows


for budget, literal, entry in itertools.product("01", repeat=3):
    original = run(budget, literal, entry, "0")
    candidate = run(budget, literal, entry, "1")
    if original != candidate:
        raise RuntimeError(f"{budget=} {literal=} {entry=} accounting changed {original=} {candidate=}")

# Requesting fast cuts alone must leave precise and ordinary prefix modes intact.
for prefix in "01":
    if run("0", "0", "0", "0", prefix, "0") != run("0", "0", "0", "1", prefix, "0"):
        raise RuntimeError(f"disabled guard path changed accounting {prefix=}")
