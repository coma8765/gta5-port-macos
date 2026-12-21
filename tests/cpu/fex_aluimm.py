"""Require native execution and exact fault-prefix accounting per immediate ALU form."""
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

cases, frames = {}, {}
for line in result.stderr.splitlines():
    if line.startswith("IMM_CASE "):
        _, seq, opcode, width, group, form, kind = line.split()
        cases[int(seq)] = int(opcode, 16), int(width), int(group), int(form), kind
    elif line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        frames[seq] = charged, native, calls, fallback

expected = set()
for opcode, widths in ((0x80, (1,)), (0x81, (2, 4, 8)), (0x83, (2, 4, 8))):
    for width in widths:
        for group in range(8):
            forms = [0]
            if width == 2 or group in (2, 3):
                forms.append(1)
            if width == 1 and group in (2, 3):
                forms.append(2)
            for form in forms:
                for kind in ("aligned", "carry", "zero", "sign", "readonly", "missing"):
                    if form and kind in ("readonly", "missing"):
                        continue
                    expected.add((opcode, width, group, form, kind))
if set(cases.values()) != expected or set(cases) != set(range(0, 2*len(expected), 2)):
    raise RuntimeError("missing immediate ALU coverage")
for seq, case in cases.items():
    charged, native, calls, fallback = (b-a for a, b in zip(frames[seq], frames[seq+1]))
    _, _, group, _, kind = case
    fault = kind == "missing" or (kind == "readonly" and group != 7)
    ok = (native, fallback) == (1, 1) if fault else (charged, native, fallback) == (3, 2, 0)
    if not ok or calls < 1:
        raise RuntimeError(f"{case} {charged=} {native=} {calls=} {fallback=}")
print(f"{len(cases)} immediate ALU differentials passed")
