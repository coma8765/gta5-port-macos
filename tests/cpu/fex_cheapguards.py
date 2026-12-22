"""Check shared guard lowering against Unicorn and the unchanged native path."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


cutmask, entry = sys.argv[1:]
base = {k: v for k, v in os.environ.items() if not k.startswith("PS5_FEX_")}
for flag in ("CONTINUOUS", "PRIMARY", "MULTIBLOCK", "PREFIX_POLLS", "FAST_GUARDS",
             "GUARDLIT", "FASTCUT", "BUDGETREG", "REGCUT", "CUTMASK", "ENTRY_FAST",
             "SINGLE_ENTRY", "ENTRY_LOCAL", "CHECKPAGE", "LARGE_REGIONS"):
    base["PS5_FEX_" + flag] = "1"
base.update(PS5_FEX_BANKS="0", PS5_FEX_PROFIT="0", PS5_FEX_AOT_CACHE="")


def run(binary, enabled, *, plan="", **options):
    env = dict(base, PS5_FEX_CHECKED_PLAN=str(plan))
    if enabled is not None:
        env["PS5_FEX_CHEAP_GUARDS"] = str(enabled)
    env.update({"PS5_FEX_" + k: str(v) for k, v in options.items()})
    result = subprocess.run([binary], env=env, stderr=subprocess.PIPE, text=True, timeout=15)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    label = f"{Path(binary).name} {enabled=} {options=}"
    counts = re.findall(r"^FEX_CHEAP_GUARDS (\d+)$", result.stderr, re.M)
    eligible = all(env["PS5_FEX_" + k] == "1" for k in
                   ("PREFIX_POLLS", "FAST_GUARDS", "FASTCUT", "BUDGETREG", "REGCUT"))
    if len(counts) != int(bool(enabled)):
        raise RuntimeError(f"{label} unexpected activation {counts}")
    if enabled and binary == cutmask and (int(counts[0]) > 0) != eligible:
        raise RuntimeError(f"{label} incorrect guard count {counts}")

    rows = []
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            seq, *v = map(int, line.split()[1:])
            if seq != len(rows):
                raise RuntimeError(f"{label} unexpected frame {seq}")
            # Charges, native instructions, calls, fallback calls, dispatches,
            # budget exits, callbacks, services, entered and chained blocks.
            rows.append(tuple(v[i] for i in (0, 1, 2, 18, 6, 7, 8, 21, 28, 29)))
    deltas = [tuple(b - a for a, b in zip(x, y)) for x, y in zip(rows, rows[1:])]
    if binary == cutmask:
        expected = []
        for n in (2, 3, 8, 16, 31, 32, 33, 34, 65):
            native = 3 * n * (n + 1) // 2 + n * n
            expected.extend(((native + n, native, 0), (n + 3, n + 3, 0)))
        # Cold refill, warm retry, two faults, then successful re-entry.
        expected.extend(((3, 3, 0), (7, 7, 0), (6, 4, 2), (5, 4, 0)))
        actual = [(d[0], d[1], d[3]) for d in deltas]
        if actual != expected:
            raise RuntimeError(f"{label} incorrect cut or refund {actual}")
    elif len(deltas) != 7 or any(d[:4] != (2101, 2100, 3, 0) for d in deltas[:2]):
        raise RuntimeError(f"{label} linked loop mismatch {deltas}")
    reports = re.findall(r"^FEX_CHECKED_PLAN recording=(\d+) entries=(\d+) submitted=(\d+)",
                         result.stderr, re.M)
    if len(reports) != bool(plan):
        raise RuntimeError(f"{label} unexpected plan log {reports}")
    return rows, tuple(map(int, reports[0])) if reports else None


# Each process checks register and memory state against Unicorn. The entry
# probe also checks precise cancellation and deadlines after its final row.
for binary in (cutmask, entry):
    if run(binary, None)[0] != run(binary, 0)[0]:
        raise RuntimeError("explicit opt-out differs from the default")
    for options in ({}, {"CUTMASK": 0}, {"ENTRY_FAST": 0}, {"REGCUT": 0},
                    {"BUDGETREG": 0}, {"FASTCUT": 0}, {"FAST_GUARDS": 0}):
        if run(binary, 0, **options)[0] != run(binary, 1, **options)[0]:
            raise RuntimeError(f"{Path(binary).name} changed accounting {options=}")

with tempfile.TemporaryDirectory() as folder:
    path = Path(folder) / "plan"
    if run(entry, 1, plan=path)[1] != (1, 0, 0):
        raise RuntimeError("missing guard plan training")
    recording, entries, submitted = run(entry, 1, plan=path)[1]
    if recording or not entries or submitted != entries:
        raise RuntimeError("matching plan did not warm")
    if run(entry, 0, plan=path)[1] != (0, 0, 0):
        raise RuntimeError("guard plan crossed modes")
