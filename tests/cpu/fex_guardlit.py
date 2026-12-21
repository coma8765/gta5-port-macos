"""Require native retirement at every prefix cut in both transfer modes."""
import itertools
import os
import subprocess
import sys


def options(banks, budget, literal):
    return dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
                PS5_FEX_PRIMARY="1", PS5_FEX_BLOCK_GUARDS="0", PS5_FEX_PREFIX_POLLS="1",
                PS5_FEX_FAST_GUARDS="1",
                PS5_FEX_BANKS=banks, PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0",
                PS5_FEX_BUDGETREG=budget, PS5_FEX_GUARDLIT=literal, PS5_FEX_PROFIT="0")


expected = [i for size in (7, 5, 4, 4, 4) for i in range(1, size + 1) for _ in range(3)]
for banks, budget, literal in itertools.product("01", repeat=3):
    env = options(banks, budget, literal)
    run = subprocess.run([sys.argv[1]], text=True, stderr=subprocess.PIPE, env=env, timeout=60)
    if run.returncode == 77:
        sys.exit(77)
    if run.returncode:
        sys.stderr.write(run.stderr)
        run.check_returncode()
    cases, frames = {}, {}
    lines = run.stderr.splitlines()
    if "FEX_FAST_GUARDS 1" not in lines:
        raise RuntimeError("fast guards inactive")
    if lines.count("FEX_GUARDLIT 1") != int(literal) or lines.count("FEX_BUDGETREG 1") != int(budget):
        raise RuntimeError("unexpected literal or budget register setting")
    for line in lines:
        if line.startswith("GUARD_CASE "):
            seq, count = map(int, line.split()[1:])
            cases[seq] = count
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            frames[seq] = charged, native, calls, fallback
    if cases != {2 * j: n for j, n in enumerate(expected)}:
        raise RuntimeError("incomplete guard cases")
    for seq, count in cases.items():
        charged, native, calls, fallback = (b-a for a, b in zip(frames[seq], frames[seq+1]))
        if (charged, native, fallback) != (count, count, 0) or not calls:
            raise RuntimeError(f"{banks=} {budget=} {literal=} {seq=} {count=} {charged=} {native=} {calls=} {fallback=}")

# Exercise the same Unicorn differential checks with whole-block admission.
# The cases deliberately stop inside a block, so native-only retirement
# is required above for the default policy, but not for this experiment.
for fast, literal in (("0", "0"), ("1", "0"), ("1", "1")):
    probe = dict(options("1", "1", literal), PS5_FEX_FAST_GUARDS=fast,
                 PS5_FEX_ENTRY_FAST="1", PS5_FEX_BLOCK_GUARDS="1")
    result = subprocess.run([sys.argv[1]], text=True, stderr=subprocess.PIPE,
                            env=probe, timeout=60, check=True)
    lines = result.stderr.splitlines()
    if lines.count("FEX_BLOCK_GUARDS 1") != 1:
        raise RuntimeError("whole-block admission inactive")
    events = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            events[seq] = values
    for j, count in enumerate(expected):
        seq = 2 * j
        if events[seq + 1][0] - events[seq][0] != count:
            raise RuntimeError(f"wrong block-guard instruction count at {seq}")
    if events[1][4] == events[0][4] or events[max(events)][1] == 0:
        raise RuntimeError("expected both short-block fallback and native execution")
