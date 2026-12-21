"""Require checked instructions to retire natively and each guard to refund precisely."""
from collections import Counter
import json
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0")
run = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
if run.returncode == 77:
    sys.exit(77)
if run.returncode:
    sys.stderr.write(run.stderr)
    run.check_returncode()

cases, frames, reasons = {}, {}, {}
for line in run.stderr.splitlines():
    if line.startswith("FPQUEUE_CASE "):
        _, seq, form, kind = line.split()
        cases[int(seq)] = int(form), kind
    elif line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("FEX_FALLBACK "):
        _, seq, payload = line.split(" ", 2)
        if seq != "total":
            reasons[int(seq)] = Counter({k: v[0] for k, v in json.loads(payload).items()})

if set(cases) != set(range(0, 392, 2)):
    raise RuntimeError("missing scalar FP cases")
for form in range(33):
    if form < 16:
        expected = Counter(native=3, mode=1, unsafe=2)
    elif form == 16:
        expected = Counter(native=6, mode=1, unsafe=5)
    else:
        expected = Counter(native=4, mode=1)
        if (form - 17) & 1:
            expected["fault"] = 1
    if Counter(kind for f, kind in cases.values() if f == form) != expected:
        raise RuntimeError(f"missing form {form}")
for seq, (form, kind) in cases.items():
    charged, native, calls, fallback = (b-a for a, b in zip(frames[seq], frames[seq+1]))
    if (native != 1 + (kind == "native") or calls < 1 or
            fallback != (kind != "native") or (kind != "fault" and charged != 3)):
        raise RuntimeError(f"{seq=} {form=} {kind=} {charged=} {native=} {calls=} {fallback=}")
    if kind in ("unsafe", "mode"):
        reason = "normal.fp_input" if kind == "unsafe" else "normal.fp_mode"
        if reasons[seq+1] - reasons[seq] != Counter({reason: 1}):
            raise RuntimeError(f"expected {reason} at {seq}")
