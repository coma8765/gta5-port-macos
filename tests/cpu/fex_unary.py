"""Check native guest instruction counts separately for each unary form."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in rows:
            raise RuntimeError(f"duplicate register unary frame {seq}")
        rows[seq] = charged, native, calls, fallback

if set(rows) != set(range(13)) or "FEX_GUEST " not in result.stderr:
    raise RuntimeError("missing register unary continuous frontend profile")

forms = [(op, bits) for op in ("INC", "DEC", "NOT", "NEG") for bits in (8, 32, 64)]
for seq, (op, bits) in enumerate(forms):
    charged, native, calls, fallback = (b - a for a, b in zip(rows[seq], rows[seq + 1]))
    samples = (4 if bits == 8 else 2) * 7 * 3
    # Native CMP and unary operation, followed by a charged service INT3.
    if (charged, native, fallback) != (3 * samples, 2 * samples, 0) or calls < samples:
        raise RuntimeError(f"{op} r{bits} {charged=} {native=} {calls=} {fallback=}")
    print(f"{op} r{bits} native={samples} fallback={fallback}")
