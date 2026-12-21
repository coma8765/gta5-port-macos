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
    if line.startswith("DOUBLE_CASE "):
        _, seq, form, kind = line.split()
        cases[int(seq)] = int(form), kind
    elif line.startswith("FEX_FRAME "):
        row = list(map(int, line.split()[1:]))
        frames[row[0]] = row[1], row[2], row[3], row[5], row[21]
    elif line.startswith("FEX_FALLBACK "):
        _, seq, payload = line.split(" ", 2)
        if seq != "total":
            reasons[int(seq)] = Counter({k: v[0] for k, v in json.loads(payload).items()})

if set(cases) != set(range(0, 448, 2)):
    raise RuntimeError("missing double cases")
for form in range(16):
    expected = Counter(native=5, mode=1, round=1, unsafe=7 if form >= 12 else 5)
    if form & 1:
        expected["native"] += 1
        expected["fault"] = 2
    if Counter(kind for f, kind in cases.values() if f == form) != expected:
        raise RuntimeError(f"missing form {form}")
helper_enabled = env.get("PS5_FEX_FP_HELPER") == "1"
for seq, (form, kind) in cases.items():
    charged, native, calls, fallback, helpers = (b-a for a, b in zip(frames[seq], frames[seq+1]))
    if (native != 1 + (kind == "native") or calls < 1 or
            helpers != int(helper_enabled and kind == "unsafe") or
            fallback + helpers != (kind != "native") or charged != (2 if kind in ("fault", "round") else 3)):
        raise RuntimeError(f"{seq=} {form=} {kind=} {charged=} {native=} {calls=} {fallback=} {helpers=}")
    if kind in ("unsafe", "mode", "round"):
        reason = "normal.fp_input" if kind == "unsafe" else "normal.fp_mode"
        if reasons[seq+1] - reasons[seq] != (Counter() if helpers else Counter({reason: 1})):
            raise RuntimeError(f"wrong {reason} accounting at {seq} with {helpers=}")
