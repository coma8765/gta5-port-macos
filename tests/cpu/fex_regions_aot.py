"""Generate the raw test image or check the synthetic static-region integration."""
from pathlib import Path
import os
import subprocess
import sys

# Guest base and sole seed 0x1700000. Each path through the loop takes 13 steps.
IMAGE = bytes.fromhex(
    "e810000000 4883c604 4883c704 83e901 75ee cc cc cc "  # CALL +21, advance, loop
    "8b16 e803000000 8907 c3 "                           # load, CALL +31, store, RET
    "83fa00 7403 01d0 c3 83f055 c3"                      # if zero XOR, else ADD
)


def check(mode, timing=True):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_")}
    env.update(PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_PROFIT="0", PS5_FEX_TIMING=str(int(timing)))
    if mode:
        env["PS5_FEX_EXPERIMENT_REGIONS"] = mode
    p = subprocess.run([sys.argv[1]], env=env, input=IMAGE, stderr=subprocess.PIPE)
    text = p.stderr.decode()
    if p.returncode:
        sys.stderr.write(text)
        p.check_returncode()
    rows = [line.split()[1:] for line in text.splitlines() if line.startswith("FEX_STATIC ")]
    totals = [line.split()[1:] for line in text.splitlines() if line.startswith("FEX_STATIC_TOTAL ")]
    if mode in (None, "0"):
        if rows or totals:
            raise RuntimeError("unexpected static activation")
        return
    if [r[0] for r in rows] != ["1", "2", "3", "4", "5", "6"] or any(r[1] != mode for r in rows):
        raise RuntimeError(f"bad static reports {rows}")
    previous = [0] * 8
    for seq, _, *values in rows:
        current = list(map(int, values))
        if any(a < b for a, b in zip(current, previous)) or (not timing and current[-1]):
            raise RuntimeError(f"bad cumulative counters {rows}")
        n, work, calls, returns, checks, partials, declines, ticks = current
        if seq == "1" and not (n and work and calls and returns):
            raise RuntimeError(f"no linked execution {rows}")
        if seq in ("2", "6") and work != previous[1]:
            raise RuntimeError(f"changed code or cancellation ran static code {rows}")
        if seq == "3" and work == previous[1]:
            raise RuntimeError(f"no restored execution {rows}")
        if mode == "native" and (checks or partials):
            raise RuntimeError(f"shadow checks on native path {rows}")
        previous = current
    if mode == "shadow" and not checks:
        raise RuntimeError(f"no checks {rows}")
    if totals != [[str(n), str(work), str(checks)]]:
        raise RuntimeError(f"bad totals {totals}")
    return n, work, calls, returns


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--fixture":
        Path(sys.argv[2]).write_bytes(IMAGE)
    else:
        check(None)
        check("0")
        check("shadow")
        if check("native") != check("native", False):
            raise RuntimeError("timing changed static work")
