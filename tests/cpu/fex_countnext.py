"""Check each scan, count and BMI2 probe against continuous FEX counters."""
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
    elif line.startswith("COUNT_CASE "):
        _, seq, form, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate probe {seq}")
        cases[int(seq)] = form, kind

expected = set()
for mnemonic in ("BSF", "BSR", "TZCNT", "LZCNT", "POPCNT"):
    for bits in ((16,) if mnemonic in ("BSF", "BSR") else (16, 32, 64)):
        expected.update((f"{mnemonic}{bits}", kind)
                        for kind in ("zero", "one", "alias", "extended", "full"))
for mnemonic in ("PEXT", "PDEP"):
    for bits in (32, 64):
        expected.update((f"{mnemonic}{bits}", kind)
                        for kind in ("zero", "full", "data-alias", "mask-alias", "extended"))
if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
        set(cases) != set(range(0, 2 * len(expected), 2)) or
        set(frames) != set(range(2 * len(expected)))):
    raise RuntimeError("incomplete checked scan, count or BMI2 coverage")

for seq, (form, kind) in cases.items():
    charged, native, calls, fallback = (b - a for a, b in zip(frames[seq], frames[seq + 1]))
    # The seed ADD is native. PDEP32 stays on Unicorn for high-mask parity.
    reference = form == "PDEP32"
    if (charged, native, fallback) != (3, 2 - reference, int(reference)) or calls < 1:
        raise RuntimeError(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{form} {kind} {charged=} {native=} {calls=} {fallback=}")
