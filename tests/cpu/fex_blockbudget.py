"""Compare checked reservation paths under the same instruction and exit schedule."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


cutmask, entry, budgetreg, *paired = sys.argv[1:]
base = {k: v for k, v in os.environ.items() if not k.startswith("PS5_FEX_")}
for flag in ("CONTINUOUS", "PRIMARY", "MULTIBLOCK", "PREFIX_POLLS", "FAST_GUARDS",
             "GUARDLIT", "FASTCUT", "BUDGETREG", "REGCUT", "CUTMASK", "ENTRY_FAST",
             "CHECKPAGE", "SINGLE_ENTRY", "ENTRY_LOCAL", "LARGE_REGIONS"):
    base["PS5_FEX_" + flag] = "1"
base.update(PS5_FEX_BANKS="0", PS5_FEX_PROFIT="0", PS5_FEX_AOT_CACHE="")


def run(binary, enabled, *, plan="", **options):
    env = dict(base, PS5_FEX_CHECKED_PLAN=str(plan))
    if enabled is not None:
        env["PS5_FEX_BLOCK_BUDGET"] = str(enabled)
    env.update({"PS5_FEX_" + k: str(v) for k, v in options.items()})
    result = subprocess.run([binary], env=env, text=True, stderr=subprocess.PIPE, timeout=10)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    label = f"{Path(binary).name} {enabled=} {options=}"
    sites = re.findall(r"^FEX_BLOCK_BUDGET (\d+)$", result.stderr, re.M)
    active = enabled and all(options.get(k, 1) for k in
                             ("BUDGETREG", "REGCUT", "FASTCUT", "PREFIX_POLLS", "FAST_GUARDS"))
    if (active and (len(sites) != 1 or not int(sites[0]))) or (not active and sites):
        raise RuntimeError(f"{label} unexpected block budget activation {sites=}")
    rows = []
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            seq, *v = map(int, line.split()[1:])
            if seq != len(rows):
                raise RuntimeError(f"{label} unexpected frame {seq}")
            # Charged, native, calls, fallback calls, mixed runs, dispatches,
            # budget exits, callbacks, services, entered blocks and chained entries.
            rows.append(tuple(v[i] for i in (0, 1, 2, 18, 4, 6, 7, 8, 21, 28, 29)))
    deltas = [tuple(b - a for a, b in zip(x, y)) for x, y in zip(rows, rows[1:])]
    if binary == cutmask:
        # The final four intervals cover a cold refill, its warm retry, two
        # faults and successful re-entry after the withheld suffix is refunded.
        expected = []
        for n in (2, 3, 8, 16, 31, 32, 33, 34, 65):
            native = 3 * n * (n + 1) // 2 + n * n
            expected.extend(((native + n, native, 0), (n + 3, n + 3, 0)))
        expected.extend(((3, 3, 0), (7, 7, 0), (6, 4, 2), (5, 4, 0)))
        actual = [(d[0], d[1], d[3]) for d in deltas]
        if actual != expected:
            raise RuntimeError(f"{label} incorrect cut or refund {actual}")
    else:
        intervals = 7 if binary == entry else 2 if binary == budgetreg else 3
        if len(deltas) != intervals or any(d[:4] != (2101, 2100, 3, 0) for d in deltas[:2]):
            raise RuntimeError(f"{label} incorrect cold or linked poll {deltas}")
    plans = re.findall(r"^FEX_CHECKED_PLAN recording=(\d+) entries=(\d+) submitted=(\d+)",
                       result.stderr, re.M)
    if len(plans) != bool(plan):
        raise RuntimeError(f"{label} unexpected plan log {plans}")
    return rows, tuple(map(int, plans[0])) if plans else None


def compare(binary, **options):
    baseline, _ = run(binary, 0, **options)
    if run(binary, 1, **options)[0] != baseline:
        raise RuntimeError(f"{Path(binary).name} changed accounting {options=}")


for settings in ({}, {"CUTMASK": 0}, {"REGCUT": 0}, {"ENTRY_FAST": 0},
                 {"FASTCUT": 0}, {"BUDGETREG": 0}):
    compare(cutmask, **settings)
# The C++ probes compare against Unicorn, including timed and asynchronous
# cancellation after their last deterministic frame.
compare(entry)
compare(entry, ENTRY_LOCAL=0, CHECKPAGE=0)
compare(budgetreg)
compare(budgetreg, PREFIX_POLLS=0)
for binary in paired:
    compare(binary, SHORT_ENTRY=1, PAIR_ENTRY=1)

with tempfile.TemporaryDirectory() as folder:
    path = Path(folder) / "plan"
    if run(entry, 1, plan=path)[1] != (1, 0, 0):
        raise RuntimeError("missing block budget training")
    recording, entries, submitted = run(entry, 1, plan=path)[1]
    if recording or not entries or submitted != entries:
        raise RuntimeError("matching block budget plan did not warm")
    for disabled in (None, 0):
        if run(entry, disabled, plan=path)[1] != (0, 0, 0):
            raise RuntimeError("block budget plan crossed modes")
