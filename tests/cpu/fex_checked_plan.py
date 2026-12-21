"""Run the standalone checked-plan differential binary on generated code."""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


def run(path, mode="", *, warm=False, multi="1", tlb=None):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1",
               PS5_FEX_COVERAGE="0", PS5_FEX_PREFIX_POLLS="0", PS5_FEX_BANKS="1",
               PS5_FEX_MULTIBLOCK=multi, PS5_FEX_CHECKED_PLAN=str(path))
    if tlb is not None:
        env.update(PS5_FEX_RAM_INLINE="1", PS5_FEX_FAST_TLB=tlb)
    result = subprocess.run([sys.argv[1], mode], env=env, capture_output=True, text=True)
    if result.returncode == 77:
        sys.exit(77)
    log = result.stderr
    if tlb is not None and log.splitlines().count("FEX_FAST_TLB 1") != int(tlb):
        raise RuntimeError("unexpected TLB policy")
    if result.returncode:
        sys.stderr.write(log)
        result.check_returncode()
    plans = re.findall(r"^FEX_CHECKED_PLAN recording=(\d+) entries=(\d+) submitted=(\d+)", log, re.M)
    expected = [("0", "2", "2") if warm else ("1" if mode == "train" else "0", "0", "0")]
    if plans != (expected if path else []):
        raise RuntimeError(log)
    frames = [list(map(int, line.split()[1:])) for line in log.splitlines()
              if line.startswith("FEX_FRAME ")]
    if len(frames) != 2:
        raise RuntimeError(log)
    delta = [b - a for a, b in zip(*frames)]
    # One ExecuteThread call, two native instructions and the INT3 charge.
    # A warm launch must actually hit on that very first call.
    if (delta[1], delta[2], delta[3], delta[5], delta[11]) != (3, 2, 1, 0, int(warm)):
        raise RuntimeError(log)


with tempfile.TemporaryDirectory() as folder:
    plan = Path(folder) / "hot"
    run("")
    run(plan, "train")
    original = plan.read_bytes()
    if struct.unpack("<QQ", original[32:]) != (0x180000, 0x180010):
        raise RuntimeError("wrong hot entry ranking")
    run(plan, warm=True)
    run(plan, "rewrite", warm=True)
    run(plan, "stale")
    run(plan, multi="0")
    if plan.read_bytes() != original:
        raise RuntimeError("existing plan replaced")
    for corrupt in (original[:17], original[:-8], original + bytes(4096),
                    original[:32] + bytes([255]) * 16):
        plan.write_bytes(corrupt)
        run(plan)
        if plan.read_bytes() != corrupt:
            raise RuntimeError("invalid file replaced")
    link = Path(folder) / "link"
    plan.write_bytes(original)
    link.symlink_to(plan)
    run(link)
    for setting, other in (("0", "1"), ("1", "0")):
        keyed = Path(folder) / ("tlb-" + setting)
        run(keyed, "train", tlb=setting)
        saved = keyed.read_bytes()
        run(keyed, tlb=other)
        if keyed.read_bytes() != saved:
            raise RuntimeError("other TLB policy replaced the plan")
        run(keyed, warm=True, tlb=setting)
