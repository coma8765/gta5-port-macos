"""Compare host windows against normal inline TLB lowering, with and without hit counts."""
import os
import re
import subprocess
import sys


def run(enabled, count, reuse):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_FEX_")}
    for key in ("CONTINUOUS", "PRIMARY", "MULTIBLOCK", "FAST_GUARDS", "PREFIX_POLLS",
                "RAM_INLINE", "RAM_LIVE", "GPU_PAGES"):
        env["PS5_FEX_" + key] = "1"
    env.update(PS5_FEX_HOST_RAM=str(enabled), PS5_FEX_HOST_RAM_COUNTS=str(count),
               PS5_FEX_RANGE_REUSE=str(reuse), PS5_FEX_ADJACENT=str(reuse),
               PS5_FEX_ADMIT="0", PS5_FEX_DIRECT_PAGE="0")
    result = subprocess.run([sys.argv[1]], env=env, text=True, stderr=subprocess.PIPE, timeout=10)
    if result.returncode:
        sys.stderr.write(result.stderr)
        if result.returncode == 77:
            sys.exit(77)
        result.check_returncode()
    markers = re.findall(r"^FEX_HOST_RAM sites=(\d+) windows=(\d+) hits=(\d+)$", result.stderr, re.M)
    if enabled:
        if len(markers) != 1:
            raise RuntimeError(f"missing host RAM counters {markers}")
        sites, windows, hits = map(int, markers[0])
        # A/B/A must check A again even with RANGE_REUSE. B replaced A's
        # ordinary TLB slot, and the direct hit never repopulates that slot.
        # Both reuse policies therefore have the same eight sites and
        # forty successful translations, with only one occupied alias slot.
        if (sites, windows, hits) != (8, 1, 40 if count else 0):
            raise RuntimeError(f"incorrect host RAM counters {markers} {count=}")
    elif markers:
        raise RuntimeError("unexpected host RAM activation")
    frames = [tuple(map(int, line.split()[1:])) for line in result.stderr.splitlines()
              if line.startswith("FEX_FRAME ")]
    if [r[0] for r in frames] != list(range(146)) or not frames[-1][2]:
        raise RuntimeError("incomplete host RAM profile")
    return [(r[1], r[2], r[5], r[19]) for r in frames]


for reuse in (0, 1):
    control = run(0, 0, reuse)
    for count in (0, 1):
        if run(1, count, reuse) != control:
            raise RuntimeError(f"retirement or fallback changed with {reuse=} {count=}")
