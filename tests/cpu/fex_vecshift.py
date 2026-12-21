"""Require one native guest instruction between setup and observation."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PROFIT="0", PS5_FEX_AOT_CACHE="")
result = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True)
sys.stderr.write(result.stderr)
if result.returncode == 77:
    sys.exit(77)
result.check_returncode()

expected = {("VPUNPCKLDQ.128", variant) for variant in range(4)}
for name in "VPSLLW VPSRLW VPSHUFD VPSHUFB VPUNPCKLQDQ".split():
    variants = 5 if name in {"VPSLLW", "VPSRLW", "VPSHUFD"} else 4
    expected.update((f"{name}.{width}", variant) for width in (128, 256) for variant in range(variants))
rows = {}
cases = {}
for line in result.stderr.splitlines():
    if line.startswith("VECSHIFT "):
        _, index, form, variant = line.split()
        if int(index) in cases:
            raise RuntimeError(f"duplicate vecshift case {index}")
        cases[int(index)] = form, int(variant)
    elif line.startswith("FEX_FRAME "):
        seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
        if seq in rows:
            raise RuntimeError(f"duplicate vecshift frame {seq}")
        rows[seq] = charged, native, calls, fallback

if not any(line.startswith("FEX_GUEST ") for line in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address FEX context")
if set(cases.values()) != expected or len(cases) != len(expected):
    raise RuntimeError(f"incomplete vecshift cases, missing {expected - set(cases.values())}")
for index, case in cases.items():
    before, after = rows[2 * index], rows[2 * index + 1]
    charged, native, calls, fallback = (b - a for a, b in zip(before, after))
    # INT3 is charged by the service adapter. Lazy vector imports may retry.
    if (charged, native, fallback) != (2, 1, 0) or calls < 1:
        raise RuntimeError(f"{case} failed native accounting {charged=} {native=} {calls=} {fallback=}")
    print(f"{case[0]} variant={case[1]} native={native} fallback={fallback}")
