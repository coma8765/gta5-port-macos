"""Require native execution of every register SETcc in the differential test."""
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
            raise RuntimeError(f"duplicate SETcc frame {seq}")
        rows[seq] = charged, native, calls, fallback

if set(rows) != set(range(17)) or "FEX_GUEST " not in result.stderr:
    raise RuntimeError("missing SETcc continuous frontend profile")

conditions = "O NO B AE E NE BE A S NS P NP L GE LE G".split()
samples = 20 * 4
for cc, name in enumerate(conditions):
    charged, native, calls, fallback = (b - a for a, b in zip(rows[cc], rows[cc + 1]))
    # CMP, MOV, SETcc, MOV, MOV must all retire natively. INT3 is a service.
    if (charged, native, fallback) != (6 * samples, 5 * samples, 0) or calls < samples:
        raise RuntimeError(f"SET{name} {charged=} {native=} {calls=} {fallback=}")
    print(f"0F {0x90 + cc:02X} SET{name} r8: {samples} native cases, {fallback} fallbacks")
