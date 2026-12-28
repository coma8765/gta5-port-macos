"""Replay private checked-PC hints for a linked synthetic ARM fallback workload."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(mode, **options):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_")}
    env.update(PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS="1",
               PS5_EXPERIMENT_ARM_NATIVE="1", PS5_FEX_MULTIBLOCK="0",
               PS5_FEX_CHECKED_PLAN=str(plan))
    env.update(options)
    result = subprocess.run([sys.argv[1], mode], env=env, capture_output=True, text=True)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    lines = result.stderr.splitlines()
    def fields(key):
        row, = [line for line in lines if line.startswith(key + " ")]
        return {k: int(v) for k, v in (item.split("=") for item in row.split()[1:])}
    profile = fields("FEX_CHECKED_PLAN")
    measured = fields("ARM_WARM")
    if measured["wall_ns"] < measured["compile_ns"] or measured["wall_ns"] < profile["ns"]:
        raise RuntimeError("preparation timer nesting")
    rows = [list(map(int, line.split()[1:])) for line in lines if line.startswith("FEX_COMPILE ")]
    first = rows[0]
    if profile["submitted"] != profile["entries"] or first[1] != measured["regions"] + 1:
        raise RuntimeError("hint submission did not match first frame")
    if len(rows) == 1:
        if mode not in ("reject", "stale") or profile["entries"] or profile["recording"]:
            raise RuntimeError("accepted stale or corrupted plan")
        return
    if len(rows) != 2 or profile["recording"] != int(mode == "train"):
        raise RuntimeError("invalid training mode")
    diff = [b - a for a, b in zip(*rows)]
    if mode == "train":
        if measured["regions"] or diff[1] < 8192 or diff[2] < 12_000_000:
            raise RuntimeError("synthetic chain did not exercise a cold frame")
    elif not 8192 <= measured["regions"] <= 16384 or not measured["compile_ns"]:
        raise RuntimeError("missing prewarming")
    elif mode == "rewrite":
        if not diff[1]:
            raise RuntimeError("stale warm translation after host rewrite")
    elif any(diff[1:4]):
        raise RuntimeError("unexpected on-demand compilation after prewarming")
    print(mode, "prewarm_ns", measured["wall_ns"], "frame2_compile_ns", diff[2])


with tempfile.TemporaryDirectory() as directory:
    plan = Path(directory) / "warm"
    run("train")
    saved = plan.read_bytes()
    if not 32 + 8192 * 8 <= len(saved) <= 32 + 16384 * 8:
        raise RuntimeError("unbounded or incomplete profile")
    run("warm")
    run("warm", PS5_EXPERIMENT_ARM_RUNTIME="1")
    run("rewrite")
    run("stale")
    run("reject", PS5_FEX_LINK_REGIONS="1")
    if plan.read_bytes() != saved:
        raise RuntimeError("profile replaced")
    for data in (saved[:-8], saved + bytes(16384 * 8)):
        plan.write_bytes(data)
        run("reject")
        if plan.read_bytes() != data:
            raise RuntimeError("bad profile replaced")
