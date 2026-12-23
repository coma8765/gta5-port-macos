"""Verify interleaved memory accesses against Unicorn and count emitted probes."""
import os
import subprocess
import sys

# Charged, native, dispatches with fallback. Each affected dispatch makes
# exactly one fallback call. The final three intervals resume the same store.
regular = ([(4, 3, 0)] * 8 + [(4, 2, 1), (3, 2, 1), (4, 3, 1)] +
            [(3, 2, 1)] * 3 + [(4, 3, 0)] + [(6, 5, 0)] * 2 + [(7, 6, 0)] +
            [(5, 4, 0)] * 2 + [(2, 2, 0), (1, 0, 1), (2, 1, 0)])


def run(enabled, direct, reuse, validated, downstream=False):
    # This fixture counts reconstruction from secondary 4 KiB TLB slots.
    # Host windows bypass those slots and have their own exact-count test.
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_HOST_RAM="0", PS5_FEX_HOST_RAM_COUNTS="0",
               PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="", PS5_FEX_ADMIT="0",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1",
               PS5_FEX_PROFIT="0", PS5_FEX_COVERAGE="0", PS5_FEX_RAM_INLINE="1",
               PS5_FEX_RAM_LIVE="1", PS5_FEX_RANGE_REUSE=str(reuse),
               PS5_FEX_ADJACENT=str(reuse), PS5_FEX_DIRECT_PAGE=str(direct),
               PS5_FEX_VALIDATED_RANGE=str(validated), PS5_FEX_CHEAP_MEMORY=str(enabled))
    expected = [(8, 7, 0)] if downstream else regular
    command = [sys.argv[1]] + (["--downstream"] if downstream else [])
    result = subprocess.run(command, env=env, stderr=subprocess.PIPE, text=True)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    frames = {}
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            row = list(map(int, line.split()[1:]))
            seq, charged, native, _, _, fallback = row[:6]
            if seq in frames:
                raise RuntimeError(f"duplicate frame {seq}")
            frames[seq] = charged, native, fallback, row[19]
    if set(frames) != set(range(2 * len(expected))):
        raise RuntimeError("missing range profiles")
    for i, wanted in enumerate(expected):
        delta = tuple(b-a for a, b in zip(frames[2*i], frames[2*i+1]))
        # Each affected dispatch makes exactly one fallback call.
        if delta != (*wanted, wanted[2]):
            raise RuntimeError(f"{i=} {enabled=} {direct=} {reuse=} {delta=} {wanted=}")
    lines = result.stderr.splitlines()

    def sites(name, active=True):
        counts = [int(line.split()[1]) for line in lines if line.startswith(f"FEX_{name} ")]
        if (active and (len(counts) != 1 or counts[0] <= 0)) or (not active and counts):
            raise RuntimeError(f"unexpected {name} sites {counts=} {enabled=} {reuse=} {direct=}")
        return sum(counts)

    cheap = sites("CHEAP_MEMORY", enabled)
    inline = sites("RAM_INLINE")
    sites("RAM_LIVE")
    adjacent = ["FEX_ADJACENT 1"] if reuse and not downstream else []
    if [s for s in lines if s.startswith("FEX_ADJACENT ")] != adjacent:
        raise RuntimeError("unexpected adjacent probe emission")
    deep = [int(s.split()[1]) for s in lines if s.startswith("FEX_VALIDATED_RANGE ")]
    # Optional builds omit the marker. With deep reuse present, the control
    # handles oldest and evicted. The treatment takes oldest first.
    if deep and (not validated or deep != [2 - enabled]):
        raise RuntimeError(f"unexpected validated sites {enabled=} {validated=} {deep=}")
    print(f"{enabled=} {reuse=} {direct=} {cheap=} {inline=} {validated=} {deep=} {downstream=}")
    return inline, cheap, bool(deep)


for page in (0, 1):
    # Eliding A from A,C,B,A must not add speculative checks for B fields.
    for enabled in (0, 1):
        probes, hits, _ = run(enabled, page, 1, 0, downstream=True)
        if probes != 7 - enabled or hits != enabled:
            raise RuntimeError(f"unexpected downstream accounting {page=} {enabled=} {probes=} {hits=}")
    for other_reuse, validated in ((0, 0), (1, 0), (1, 1)):
        before, _, deep = run(0, page, other_reuse, validated)
        after, hits, active = run(1, page, other_reuse, validated)
        # Exactly five programs qualify: exact, slice, overwrite, oldest, field.
        # Range reuse covers the first three. Deep reuse adds oldest.
        saved = 5 - 3 * other_reuse - deep
        if deep != active or hits != 5 or before - after != saved:
            raise RuntimeError(f"unexpected proof accounting {page=} {before=} {after=} {hits=} {saved=}")
