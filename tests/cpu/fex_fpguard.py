"""Verify individual FP guard retirements and precise side exits."""
from collections import Counter
import json
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_VEX_PROFILE="1", PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
           PS5_FEX_AOT_CACHE="", PS5_FEX_PROFIT="0")
result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()

frames = {}
cases = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in frames:
            raise RuntimeError(f"duplicate frame {seq}")
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("FPGUARD_CASE "):
        _, seq, op, source, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate case {seq}")
        cases[int(seq)] = op, source, kind

if "FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 238, 2)):
    raise RuntimeError("missing continuous frontend or FP guard cases")
for op in ("VADDSS", "VSUBSS", "VMULSS", "VDIVSS", "VFMADD213SS",
           "VADDPS", "VADDPD", "VSUBPS", "VSUBPD", "VMULPS", "VMULPD"):
    for source in ("reg", "mem"):
        if source == "mem" and op == "VFMADD213SS":
            continue
        expected = Counter(native=2, low=1, high=1, nan=1)
        if source == "mem":
            expected.update(fault=1)
        elif op.endswith("SS") and op != "VSUBSS":
            expected.update(clear=1)
        actual = Counter(kind for name, src, kind in cases.values() if (name, src) == (op, source))
        if actual != expected:
            raise RuntimeError(f"incomplete {op} {source} coverage {actual}")

inline_div = env.get("PS5_FEX_INLINE_DIVSS") == "1" and env.get("PS5_FEX_FP_HELPER") == "1"
for seq, (op, source, kind) in cases.items():
    charged, native, calls, fallback = (
        b - a for a, b in zip(frames[seq], frames[seq + 1])
    )
    # ADD must retire exactly once across vector and memory refills.
    # INT3 is unreachable on a failed read or rejected corrected division.
    fault = kind == "fault" or (op, source, kind) == ("VDIVSS", "reg", "nan")
    direct = kind == "native" or (inline_div and (op, source) == ("VDIVSS", "mem") and not fault)
    if env.get("PS5_FEX_FINITE_LEGACY") == "1" and env.get("PS5_FEX_FP_HELPER") == "1":
        legacy = op.endswith(("PS", "PD")) or op == "VSUBSS" or (source == "mem" and op in ("VADDSS", "VMULSS"))
        direct |= legacy and kind in ("low", "high")
    if (calls < 1 or native != 1 + direct or
            (not fault and charged != 3) or
            (direct and fallback) or (kind == "fault" and fallback != 1)):
        raise RuntimeError(f"{op} {source} {kind} {charged=} {native=} {calls=} {fallback=}")
    print(f"{op} {source} {kind} frame {seq} {charged=} {native=} {fallback=}")

# Attribute calls, instructions and elapsed nanoseconds exactly once.
def totals(label):
    line, = (s for s in result.stderr.splitlines() if s.startswith(label + " total "))
    rows = json.loads(line.split(" ", 2)[2])
    return {k: v for k, v in rows.items() if "fp_input" in k.split(".")}


guard = totals("FEX_FALLBACK")
detail = totals("FEX_OPCODES")
if not detail or any(".fp_input.m" not in k for k in detail):
    raise RuntimeError(f"missing or invalid FP guard encodings {detail}")
for field in range(3):
    if sum(v[field] for v in guard.values()) != sum(v[field] for v in detail.values()):
        raise RuntimeError(f"FP guard counter mismatch {field}")
