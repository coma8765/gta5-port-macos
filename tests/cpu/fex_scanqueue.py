"""Check each BSF, BSR and NOP probe against continuous FEX counters."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if result.returncode:
    sys.stderr.write(result.stderr)
    result.check_returncode()

frames = {}
cases = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate frame {seq}")
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("SCAN_CASE "):
        _, seq, form, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate probe {seq}")
        cases[int(seq)] = form, kind

expected = {(f"NOP{size}", "padding") for size in range(3, 11)}
for mnemonic in ("BSF", "BSR"):
    for bits in (32, 64):
        expected.update((f"{mnemonic}{bits}r", kind)
                        for kind in ("zero", "one", "alias", "extended"))
        expected.update((f"{mnemonic}{bits}m", kind)
                        for kind in ("zero", "sib", "rip", "split", "fault", "readonly"))
if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
        set(cases) != set(range(0, 2 * len(expected), 2)) or
        set(frames) != set(range(2 * len(expected)))):
    raise RuntimeError("incomplete checked scan or NOP coverage")

for seq, (form, kind) in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    # Only ADD may retire natively on a page exit. INT3 is a service.
    if kind in ("split", "fault"):
        ok = native == 1 and fallback == 1 and (kind == "fault" or charged == 3)
    else:
        ok = (charged, native, fallback) == (3, 2, 0)
    if not ok or calls < 1:
        raise RuntimeError(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
