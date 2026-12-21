"""Check that both scalar widths and both packed moves execute inside FEX."""
import subprocess
import sys

result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        sequence, charged, native, calls, native_ns, fallback, *_ = map(int, line.split()[1:])
        if sequence in rows:
            raise RuntimeError(f"duplicate vector profile frame {sequence}")
        rows[sequence] = charged, native, calls, fallback

for size, mnemonic in ((4, "VMOVSS"), (8, "VMOVSD")):
    if size not in rows or size + 1 not in rows:
        raise RuntimeError(f"missing {mnemonic} profile frames")
    charged, native, calls, fallback = (
        b - a for a, b in zip(rows[size], rows[size + 1])
    )
    # Refilling a checked memory translation may add a FEX invocation.
    # Only the final INT3 should consume a non-native instruction.
    if (charged, native, fallback) != (5, 4, 0) or calls < 1:
        raise RuntimeError(
            f"{mnemonic} expected four native moves and one service, "
            f"got {charged=} {native=} {calls=} {fallback=}"
        )

moves = tuple(b - a for a, b in zip(rows[16], rows[17]))
if moves[:2] != (11, 10) or moves[3]:
    raise RuntimeError(f"expected 10 native moves without fallback, got {moves}")
