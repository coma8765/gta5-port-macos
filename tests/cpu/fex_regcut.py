"""Compare exact interior cuts with and without the x24 register cut."""
import itertools
import os
import subprocess
import sys


def run(enabled, literal, entry, budget="1", fast="1", prefix="1", guards="1"):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_BANKS="0",
               PS5_FEX_MULTIBLOCK="1", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_PREFIX_POLLS=prefix, PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="",
               PS5_FEX_BUDGETREG=budget, PS5_FEX_FAST_GUARDS=guards, PS5_FEX_ENTRY_FAST=entry,
               PS5_FEX_GUARDLIT=literal, PS5_FEX_FASTCUT=fast, PS5_FEX_REGCUT=enabled)
    if "--poll-share" in sys.argv[2:]:
        env.update(PS5_FEX_POLL_SHARE="1", PS5_FEX_CUTMASK="1")
    result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    sys.stderr.write(result.stderr)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    lines = result.stderr.splitlines()
    if "--poll-share" in sys.argv[2:]:
        sites = [int(line.split()[1]) for line in lines if line.startswith("FEX_POLL_SHARE ")]
        if literal == fast == prefix == guards == "1":
            if len(sites) != 1 or sites[0] <= 0:
                raise RuntimeError(f"no cancellation address reuse {sites=}")
        elif sites:
            raise RuntimeError(f"unexpected cancellation sharing {sites=}")
    active = all(flag == "1" for flag in (enabled, budget, fast, prefix, guards))
    if lines.count("FEX_REGCUT 1") != int(active):
        raise RuntimeError(f"wrong register cut mode {enabled=} {budget=} {fast=} {prefix=} {guards=}")
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            # Charged, native, calls, fallback, entered blocks and chained entries.
            rows[seq] = tuple(values[i] for i in (0, 1, 2, 4, 28, 29))
    if set(rows) != set(range(7)):
        raise RuntimeError(f"missing frames {rows}")
    for n in (1, 2):
        delta = tuple(b - a for a, b in zip(rows[n - 1], rows[n]))
        if delta[:4] != (2101, 2100, 3, 0) or not delta[4] > delta[5] > 0:
            raise RuntimeError(f"{budget=} {literal=} {entry=} {fast=} loop={n} unexpected counters {delta}")
    refill = tuple(b - a for a, b in zip(rows[2], rows[3]))
    if refill[:2] != (3, 3) or refill[3]:
        raise RuntimeError(f"refill replayed a prefix or skipped the cut {refill}")
    # Each cut retires i instructions three times, then all eight and INT3.
    delta = tuple(b - a for a, b in zip(rows[4], rows[5]))
    if delta[:2] != (180, 172) or delta[3] or not delta[2]:
        raise RuntimeError(f"snapshot/CFG cuts lost native work {delta}")
    return rows


def compare(literal, entry, **modes):
    original = run("0", literal, entry, **modes)
    candidate = run("1", literal, entry, **modes)
    if original != candidate:
        raise RuntimeError(f"{literal=} {entry=} {modes=} accounting changed {original=} {candidate=}")


for literal, entry in itertools.product("01", repeat=2):
    compare(literal, entry)

# Each dependency is independently required, even when REGCUT is requested.
for mode in ("budget", "fast", "prefix", "guards"):
    compare("0", "0", **{mode: "0"})
