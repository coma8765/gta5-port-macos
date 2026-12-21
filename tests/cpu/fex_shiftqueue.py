"""Check native group 2 shift execution and exact fallback prefixes on denied RMW."""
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
        frames[seq] = charged, native, fallback

expected = []
for group in (4, 5, 7):
    for width, forms in ((1, 4), (2, 3), (4, 1), (8, 1)):
        for form in range(forms):
            expected.extend([(group, width, form, False)] * 11)  # CL
            if not form:
                expected.extend([(group, width, form, True)] * 3)
            expected.extend([(group, width, form, False)] * 5)   # implicit one and imm8
if "FEX_GUEST " not in result.stderr or set(frames) != set(range(2 * len(expected))):
    raise RuntimeError("missing shift execution profiles")
for i, (group, width, form, fault) in enumerate(expected):
    delta = tuple(b-a for a, b in zip(frames[2*i], frames[2*i+1]))
    ok = delta[1:] == (1, 1) if fault else delta == (3, 2, 0)
    if not ok:
        raise RuntimeError(f"shift {i} {group=} {width=} {form=} {fault=} {delta=}")
print(f"{len(expected)} shift differentials passed")
