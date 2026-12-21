"""Require native F7 execution and exact pre-fault prefix accounting."""
import os
import subprocess
import sys

env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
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
            raise RuntimeError(f"duplicate F7 frame {seq}")
        frames[seq] = charged, native, calls, fallback
    elif line.startswith("F7_CASE "):
        _, seq, group, width, form, kind = line.split()
        if int(seq) in cases:
            raise RuntimeError(f"duplicate F7 case {seq}")
        cases[int(seq)] = int(group), int(width), int(form), kind

if ("FEX_GUEST " not in result.stderr or set(cases) != set(range(0, 2 * len(cases), 2))
        or set(frames) != set(range(2 * len(cases)))):
    raise RuntimeError("missing checked F7 frames")
for width in (4, 8):
    for group in (0, 2, 3, 4, 5, 6, 7):
        required = {(0, "native"), (0, "missing")}
        if group in (2, 3):
            required.add((0, "protected"))
        if group >= 4:
            required.update((form, "native") for form in range(1, 3 if group == 6 else 4))
        if group >= 6:
            required.update((form, "divide") for form in (0, 1))
            if width == 8:
                required.update((form, "long") for form in (0, 1))
        for form, kind in required:
            if (group, width, form, kind) not in cases.values():
                raise RuntimeError(f"missing F7 /{group} {width=} {form=} {kind=}")
for seq, case in cases.items():
    charged, native, calls, fallback = (b-a for a, b in zip(frames[seq], frames[seq+1]))
    # CMP retires once. The second operation must be native unless the
    # checked guard explicitly delegates an exception or a long dividend.
    if case[-1] == "native":
        ok = (charged, native, fallback) == (3, 2, 0)
    else:
        ok = native == 1 and fallback >= 1
    if not ok or calls < 1:
        raise RuntimeError(f"F7 {case} {charged=} {native=} {fallback=} {calls=}")
print(f"{len(cases)} F7 differentials passed")
