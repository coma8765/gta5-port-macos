"""Require both address classes to translate and retire natively."""
import os
import re
import subprocess
import sys

for enabled, reuse in ((0, 1), (1, 0), (1, 1)):
    env = dict(os.environ, PS5_FEX_DIRECT_PAGE=str(enabled), PS5_FEX_RANGE_REUSE=str(reuse),
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1", PS5_FEX_PROFIT="0",
               PS5_FEX_COVERAGE="0")
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
    sys.stderr.write(result.stderr)
    result.check_returncode()
    markers = re.findall(r"^FEX_DIRECT_PAGE stack=(\d+) data=(\d+)$", result.stderr, re.M)
    if len(markers) != enabled or any(not int(n) for pair in markers for n in pair):
        raise RuntimeError(f"unexpected translation counts {enabled=} {reuse=} {markers=}")
    rows = {}
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            rows[seq] = charged, native, fallback
    delta = tuple(b - a for a, b in zip(rows[0], rows[1]))
    if delta != (13, 10, 0):
        raise RuntimeError(f"unexpected guest retirements {enabled=} {reuse=} {delta=}")
