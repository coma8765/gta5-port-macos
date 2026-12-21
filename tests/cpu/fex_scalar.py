"""Require a native retirement for each qualified register instruction."""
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
        sequence, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if sequence in rows:
            raise RuntimeError(f"duplicate scalar frame {sequence}")
        rows[sequence] = charged, native, calls, fallback
if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address context")

accepted = (
    "VFMADD213SD", "VFMSUB213SS", "VFMSUB213SD", "VFNMADD213SS",
    "VFNMADD213SD", "VFNMSUB213SS", "VFNMSUB213SD", "VDIVSS",
    "VFMADD213SS baseline", "SD rhs alias", "SD signed zero",
    "SD bounds", "VDIVSS rhs alias",
)
guard_cases = (
    "SD sNaN", "SD qNaN", "SD denormal", "SD below bound", "SD above bound",
    "SS invalid", "SD precision clear", "VDIVSS destructive",
    "VDIVSS outside bound", "VDIVSS negative zero divisor",
)
for i, name in enumerate(accepted + guard_cases):
    start, end = rows[2 * i], rows[2 * i + 1]
    charged, native, calls, fallback = (b - a for a, b in zip(start, end))
    # INT3 is a service. The zero divisor faults before reaching it.
    # Destructive division uses the guarded legacy SSE path.
    if i < len(accepted) or name == "VDIVSS destructive":
        if (charged, native, fallback) != (2, 1, 0) or calls < 1:
            raise RuntimeError(f"{name} expected one native instruction, got {start} -> {end}")
    elif native != 0:
        raise RuntimeError(f"{name} should decline, got {start} -> {end}")
    print(f"{name} {charged=} {native=} {calls=} {fallback=}")
