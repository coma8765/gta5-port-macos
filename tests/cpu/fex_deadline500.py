"""Prove the primary native clock phase independently of its 1024-charge dispatch cap."""
import os
import re
import subprocess
import sys


def run(mode, budget, enabled):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_FEX_")}
    for key in ("PRIMARY", "CONTINUOUS", "MULTIBLOCK", "PREFIX_POLLS", "FAST_GUARDS",
                "BUDGETREG", "ENTRY_FAST", "FASTCUT", "REGCUT", "CUTMASK"):
        env["PS5_FEX_" + key] = "1"
    env.update(PS5_FEX_ADMIT="0", PS5_FEX_BANKS="0", PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="")
    if enabled is not None:
        env["PS5_FEX_DEADLINE_500X"] = str(enabled)
    proc = subprocess.run([sys.argv[1], mode, str(budget)], env=env, stderr=subprocess.PIPE,
                          text=True, timeout=15)
    if proc.returncode:
        sys.stderr.write(proc.stderr)
        if proc.returncode == 77:
            sys.exit(77)
        proc.check_returncode()
    label = f"{mode=} {budget=} {enabled=}"
    markers = re.findall(r"^FEX_DEADLINE_500X interval=512000 polls=(\d+) skipped=(\d+)$",
                         proc.stderr, re.M)
    rows = [list(map(int, line.split()[1:])) for line in proc.stderr.splitlines()
            if line.startswith("FEX_FRAME ")]
    if [row[0] for row in rows] != [0, 1]:
        raise RuntimeError(f"{label} missing counters")
    # Total, native, dispatch slices, fallback charges and fallback calls.
    result = tuple(rows[1][i] - rows[0][i] for i in (1, 2, 3, 5, 19))
    charges = {"expired": 0, "fault": 1, "stop": 1}.get(mode, budget)
    fallback = int(mode in ("fault", "fallback"))
    if result[:2] != (charges, charges-fallback) or result[3:] != (fallback, fallback):
        raise RuntimeError(f"{label} incorrect charges {result}")
    if mode == "loop" and result[2] != 1 + (budget-1+1023)//1024:
        raise RuntimeError(f"{label} dispatch cap changed {result}")
    # The first charge sees the original remaining budget. A stop before the
    # second charge must win even when that second charge would poll.
    def due(period):
        return (budget+period-1)//period - (budget-charges+period-1)//period
    expected = [(str(due(512000)), str(due(1024)-due(512000)))] if enabled else []
    if markers != expected:
        raise RuntimeError(f"{label} expected {expected}, saw {markers}")
    return result


for mode, budgets in (("loop", (1, 2, 1024, 1025, 512000, 512001, 1024037)),
                      ("stop", (1025, 512001, 512002)), ("expired", (512001,)),
                      ("fault", (1024,)), ("fallback", (512002,))):
    for budget in budgets:
        control = run(mode, budget, 0)
        if run(mode, budget, 1) != control:
            raise RuntimeError(f"{mode=} {budget=} accounting changed")
        if mode == "loop" and budget == 1025 and run(mode, budget, None) != control:
            raise RuntimeError("default deadline accounting changed")
