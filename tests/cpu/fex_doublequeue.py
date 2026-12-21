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

if set(cases) != set(range(0, 416, 2)):
    raise RuntimeError("missing double cases")
for form in range(16):
    expected = Counter(native=5, mode=1, finite=3, unsafe=4 if form >= 12 else 2)
    if form == 4:
        expected["unsafe"] += expected.pop("finite")
    if form & 1:
        expected["native"] += 1
        expected["fault"] = 2
    if Counter(kind for f, kind in cases.values() if f == form) != expected:
        raise RuntimeError(f"missing form {form}")
helper_enabled = env.get("PS5_FEX_FP_HELPER") == "1"
helper_count = 0
for seq, (form, kind) in cases.items():
    if kind == "finite":
        direct = form < 12 and helper_enabled and env.get("PS5_FEX_FINITE_LEGACY") == "1"
        kind = "native" if direct else "unsafe"
    charged, native, calls, fallback, helpers = (b-a for a, b in zip(frames[seq], frames[seq+1]))
    if (native != 1 + (kind == "native") or calls < 1 or
            helpers not in (0, 1) or (helpers and (not helper_enabled or kind != "unsafe")) or
            fallback + helpers != (kind != "native") or (kind != "fault" and charged != 3)):
        raise RuntimeError(f"{seq=} {form=} {kind=} {charged=} {native=} {calls=} {fallback=} {helpers=}")
    helper_count += helpers
    if kind in ("unsafe", "mode"):
        reason = "normal.fp_input" if kind == "unsafe" else "normal.fp_mode"
        if reasons[seq+1] - reasons[seq] != (Counter() if helpers else Counter({reason: 1})):
            raise RuntimeError(f"wrong {reason} accounting at {seq} with {helpers=}")
if helper_enabled and not helper_count:
    raise RuntimeError("no unsafe double inputs handled by the enabled FP helper")
