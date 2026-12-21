"""Verify emitted entry modes, exact loop counters and checked-plan isolation."""
import itertools
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def run(short=None, pair=None, *, pages=1, budget=1, local=0, plan=""):
    # No preset or inherited FEX knobs. Enable every prerequisite explicitly.
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_FEX_")}
    for mode in ("CONTINUOUS", "PRIMARY", "MULTIBLOCK", "PREFIX_POLLS",
                 "FAST_GUARDS", "GUARDLIT", "ENTRY_FAST", "FASTCUT", "SINGLE_ENTRY"):
        env["PS5_FEX_" + mode] = "1"
    env.update(PS5_FEX_BANKS="0", PS5_FEX_PROFIT="0", PS5_FEX_CHECKPAGE=str(pages),
               PS5_FEX_BUDGETREG=str(budget), PS5_FEX_REGCUT=str(budget),
               PS5_FEX_CUTMASK=str(budget), PS5_FEX_ENTRY_LOCAL=str(local),
               PS5_FEX_RETAIN_FLAGS=str(local),
               PS5_FEX_CHECKED_PLAN=str(plan))
    if short is not None:
        env["PS5_FEX_SHORT_ENTRY"] = str(short)
    if pair is not None:
        env["PS5_FEX_PAIR_ENTRY"] = str(pair)
    result = subprocess.run([sys.argv[1]], env=env, text=True, stderr=subprocess.PIPE, timeout=10)
    label = f"{short=} {pair=} {pages=} {budget=} {local=}"
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    lines = result.stderr.splitlines()
    for mode, active in (("SINGLE_ENTRY", True), ("BUDGETREG", budget), ("REGCUT", budget),
                         ("CUTMASK", budget), ("CHECKPAGE", pages), ("ENTRY_LOCAL", local),
                         ("RETAIN_FLAGS", local),
                         ("SHORT_ENTRY", pages and budget and short), ("PAIR_ENTRY", pages and pair)):
        if lines.count(f"FEX_{mode} 1") != int(bool(active)):
            raise RuntimeError(f"{label} unexpected {mode} activation")
    shared = [int(line.split()[1]) for line in lines if line.startswith("FEX_SHARED_FLAG_GUARDS ")]
    if (local and not any(shared)) or (not local and shared):
        raise RuntimeError(f"{label} unexpected flag sharing {shared}")
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            index, *values = map(int, line.split()[1:])
            if index in rows:
                raise RuntimeError(f"{label} duplicate frame {index}")
            # Charges, native instructions, calls, fallback, blocks and chained entries.
            rows[index] = tuple(values[i] for i in (0, 1, 2, 4, 28, 29))
    if set(rows) != set(range(4)):
        raise RuntimeError(f"{label} missing counters {rows}")
    for i in (1, 2):
        delta = tuple(b - a for a, b in zip(rows[i - 1], rows[i]))
        if delta[:4] != (2101, 2100, 3, 0) or not delta[4] > delta[5] > 0:
            raise RuntimeError(f"{label} linked loop {i} counters {delta}")
    reports = re.findall(r"^FEX_CHECKED_PLAN recording=(\d+) entries=(\d+) submitted=(\d+)",
                         result.stderr, re.M)
    if len(reports) != bool(plan):
        raise RuntimeError(f"{label} unexpected plan log {reports}")
    return rows, tuple(map(int, reports[0])) if plan else None


baseline, _ = run()
for short, pair in itertools.product((0, 1), repeat=2):
    if run(short, pair)[0] != baseline:
        raise RuntimeError(f"entry accounting changed for {short=} {pair=}")
if run(1, 1, pages=0)[0] != run(0, 0, pages=0)[0]:
    raise RuntimeError("disabled page filter changed entry accounting")

if run(0, 1, budget=0)[0] != run(0, 0, budget=0)[0]:
    raise RuntimeError("paired load changed memory-budget accounting")
if run(1, 1, local=1)[0] != run(0, 0, local=1)[0]:
    raise RuntimeError("combined entry changed local accounting")

# A plan trained with both options must survive an exact warm replay and
# be rejected if either option alone changes.
with tempfile.TemporaryDirectory() as root:
    path = Path(root) / "plan"
    if run(1, 1, plan=path)[1] != (1, 0, 0):
        raise RuntimeError("did not record plan")
    recording, entries, submitted = run(1, 1, plan=path)[1]
    if recording or not entries or submitted != entries:
        raise RuntimeError("matching plan did not warm")
    for short, pair in ((0, 1), (1, 0)):
        if run(short, pair, plan=path)[1] != (0, 0, 0):
            raise RuntimeError(f"plan reused across {short=} {pair=}")
