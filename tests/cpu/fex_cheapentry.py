"""Check reservation codegen against Unicorn and unchanged checked-entry accounting."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


cutmask, entry, budgetreg = sys.argv[1:]
base = {k: v for k, v in os.environ.items() if not k.startswith("PS5_FEX_")}
for name in ("CONTINUOUS", "PRIMARY", "MULTIBLOCK", "PREFIX_POLLS", "FAST_GUARDS",
             "GUARDLIT", "FASTCUT", "BUDGETREG", "REGCUT", "CUTMASK", "ENTRY_FAST",
             "CHECKPAGE", "SINGLE_ENTRY", "ENTRY_LOCAL", "LARGE_REGIONS", "BLOCK_BUDGET"):
    base["PS5_FEX_" + name] = "1"
base.update(PS5_FEX_BANKS="0", PS5_FEX_PROFIT="0", PS5_FEX_DIRECT_PAGE="0", PS5_FEX_AOT_CACHE="")


def run(binary, mode, *, active=True, plan="", **settings):
    env = dict(base, PS5_FEX_CHECKED_PLAN=str(plan))
    if mode is not None:
        env["PS5_FEX_CHEAP_ENTRY"] = str(mode)
    env.update({"PS5_FEX_" + k: str(v) for k, v in settings.items()})
    result = subprocess.run([binary], env=env, stderr=subprocess.PIPE, text=True, timeout=10)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    label = f"{Path(binary).name} {mode=} {settings=}"
    sites = re.findall(r"^FEX_CHEAP_ENTRY (\d+)$", result.stderr, re.M)
    if mode == 1:
        if len(sites) != 1 or bool(int(sites[0])) != active:
            raise RuntimeError(f"{label} wrong activation {sites=}")
    elif sites:
        raise RuntimeError(f"{label} unexpected activation {sites=}")

    rows = []
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            if seq != len(rows) or len(values) not in (32, 36):
                raise RuntimeError(f"{label} unexpected frame {line}")
            # Compare every counter except elapsed times, including checked IR if present.
            rows.append(tuple(v for i, v in enumerate(values) if i not in (3, 5, 11, 14, 16, 17, 19)))
    deltas = [tuple(b - a for a, b in zip(x, y)) for x, y in zip(rows, rows[1:])]
    if binary == cutmask:
        expected = []
        for n in (2, 3, 8, 16, 31, 32, 33, 34, 65):
            native = 3 * n * (n + 1) // 2 + n * n
            expected.extend(((native + n, native, 0), (n + 3, n + 3, 0)))
        # Cold refill, warm retry, two faults and restored budget on re-entry.
        expected.extend(((3, 3, 0), (7, 7, 0), (6, 4, 2), (5, 4, 0)))
        actual = [(d[0], d[1], d[12]) for d in deltas]  # charged, native, fallback calls
        if actual != expected:
            raise RuntimeError(f"{label} wrong reservation or refund {actual}")
    else:
        if len(deltas) != (7 if binary == entry else 2) or any(
                d[:4] != (2101, 2100, 3, 0) for d in deltas[:2]):
            raise RuntimeError(f"{label} wrong loop accounting {deltas}")
        if binary == entry and any(d[:4] != (11, 10, 1, 0) for d in deltas[4:6]):
            raise RuntimeError(f"{label} wrong singleton accounting {deltas}")

    plans = re.findall(r"^FEX_CHECKED_PLAN recording=(\d+) entries=(\d+) submitted=(\d+)",
                       result.stderr, re.M)
    if len(plans) != bool(plan):
        raise RuntimeError(f"{label} unexpected plan log {plans}")
    return rows, tuple(map(int, plans[0])) if plans else None


def compare(binary, **settings):
    baseline, _ = run(binary, 0, **settings)
    if run(binary, 1, **settings)[0] != baseline:
        raise RuntimeError(f"{Path(binary).name} accounting changed {settings=}")


for packed in (0, 1):
    compare(cutmask, BLOCK_BUDGET=packed, SINGLE_ENTRY=0)
    compare(entry, BLOCK_BUDGET=packed, CUTMASK=0)
    compare(budgetreg, BLOCK_BUDGET=packed)
for flag in ("CHECKPAGE", "ENTRY_FAST", "FASTCUT", "REGCUT", "BUDGETREG", "FAST_GUARDS", "PREFIX_POLLS"):
    compare(budgetreg, active=False, **{flag: 0})
compare(entry, active=False, SINGLE_ENTRY=0, CUTMASK=0)

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "plan"
    if run(entry, 1, plan=path)[1] != (1, 0, 0):
        raise RuntimeError("missing cheap entry training")
    recording, entries, submitted = run(entry, 1, plan=path)[1]
    if recording or not entries or submitted != entries:
        raise RuntimeError("matching cheap entry plan did not warm")
    for disabled in (None, 0):
        if run(entry, disabled, plan=path)[1] != (0, 0, 0):
            raise RuntimeError("cheap entry plan crossed modes")
