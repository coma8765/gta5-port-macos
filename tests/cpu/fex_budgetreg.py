"""Check cold and warm linked-loop accounting in both checked poll modes."""
import itertools
import os
import subprocess
import sys

for prefix, enabled in itertools.product(("0", "1"), repeat=2):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_BANKS="0",
               PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0", PS5_FEX_PREFIX_POLLS=prefix,
               PS5_FEX_BUDGETREG=enabled, PS5_FEX_AOT_CACHE="")
    result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    sys.stderr.write(result.stderr)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    lines = result.stderr.splitlines()
    if lines.count("FEX_BUDGETREG 1") != int(enabled) or lines.count("FEX_PREFIX_POLLS 1") != int(prefix):
        raise RuntimeError("wrong dispatcher or polling mode")
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            index, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            rows[index] = charged, native, calls, fallback
    for n in (1, 2):
        delta = tuple(b - a for a, b in zip(rows[n - 1], rows[n]))
        if delta != (2101, 2100, 3, 0):
            raise RuntimeError(f"{prefix=} {enabled=} loop={n} unexpected counters {delta}")
