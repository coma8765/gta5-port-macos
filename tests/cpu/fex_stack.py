"""Require native stack execution before accepting the differential result."""
import subprocess
import sys

result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True)
sys.stderr.write(result.stderr)
result.check_returncode()
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        rows[seq] = charged, native, calls, fallback
charged, native, calls, fallback = (b-a for a, b in zip(rows[0], rows[1]))
if (charged, native, fallback) != (7, 6, 0) or calls < 1:
    raise RuntimeError(f"expected six native stack operations, got {charged=} {native=} {calls=} {fallback=}")
