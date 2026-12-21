"""Check every ROL/ROR retirement and the exact prefix at a memory exit."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if result.returncode == 77:
    sys.exit(77)
if result.returncode:
    sys.stderr.write(result.stderr)
    result.check_returncode()

frames = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate frame {seq}")
        frames[seq] = charged, native, calls, fallback

expected = []
for mnemonic in ("ROL", "ROR"):
    for bits, operands in ((8, ("mem", "r11b", "cl", "ah")), (16, ("mem", "r11w", "cx")),
                           (32, ("mem",)), (64, ("mem",))):
        for operand in operands:
            label = f"{mnemonic} {operand}/{bits}"
            for count in (0, 1, 2, bits-1, bits, bits+1, 31, 32, 63, 64, 255):
                expected.append((label, f"CL={count}", "native"))
            if operand == "mem":
                for case in ("readonly CL=0", "readonly CL=3", "missing CL=1"):
                    expected.append((label, case, "fault"))
                if bits > 8:
                    expected.append((label, "CL=3", "split"))
            expected.append((label, "implicit one", "native"))
            for count in (0, 2, bits, bits+1, 32, 64, 255):
                expected.append((label, f"imm={count}", "native"))
                if operand == "mem" and count == 0:
                    expected.append((label, "readonly imm=0", "fault"))

if "FEX_GUEST " not in result.stderr or set(frames) != set(range(2 * len(expected))):
    raise RuntimeError("missing rotate profiles")
for i, (label, case, kind) in enumerate(expected):
    charged, native, calls, fallback = (b-a for a, b in zip(frames[2*i], frames[2*i+1]))
    # CMP seeds flags before the rotate. INT3 is a service.
    if kind == "native":
        ok = (charged, native, fallback) == (3, 2, 0)
    else:
        ok = native == 1 and fallback == 1 and (kind == "fault" or charged == 3)
    if not ok or calls < 1:
        raise RuntimeError(f"{label} {case} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{label} {case} {kind} {charged=} {native=} {calls=} {fallback=}")
