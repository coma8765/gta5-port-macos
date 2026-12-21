"""Check native guest instruction counts separately for each shift form."""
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
            raise RuntimeError(f"duplicate register shift frame {seq}")
        rows[seq] = charged, native, calls, fallback

if set(rows) != set(range(15)) or "FEX_GUEST " not in result.stderr:
    raise RuntimeError("missing register shift continuous frontend profile")

forms = [(op, bits, code) for op in ("SHL", "SHR", "SAR")
         for bits in (32, 64) for code in ("D1", "C1")]
for seq, (op, bits, code) in enumerate(forms):
    charged, native, calls, fallback = (b - a for a, b in zip(rows[seq], rows[seq + 1]))
    samples = (11 if code == "C1" else 1) * 2 * 6
    # Require native CMP, shift, SETO and SETB. INT3 is charged separately.
    if (charged, native, fallback) != (5 * samples, 4 * samples, 0) or calls < samples:
        raise RuntimeError(f"{code} {op} r{bits} {charged=} {native=} {calls=} {fallback=}")
    print(f"{code} {op} r{bits} native={samples} fallback={fallback}")

for seq, code in enumerate(("C1", "D1"), start=len(forms)):
    _, native, calls, fallback = (b - a for a, b in zip(rows[seq], rows[seq + 1]))
    if (native, fallback) != (1, 1) or calls < 1:
        raise RuntimeError(f"{code} protected memory {native=} {calls=} {fallback=}")
