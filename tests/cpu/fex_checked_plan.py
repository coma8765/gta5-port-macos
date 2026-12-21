"""Run the standalone checked-plan differential binary on generated code."""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


# Train one option at a time, including the two moved from bits 29 and 30.
OPTIONS = ("GUARDLIT", "ENTRY_FAST", "FASTCUT", "CHECKPAGE", "SINGLE_ENTRY",
           "ENTRY_LOCAL", "REGCUT", "CUTMASK", "RAM_INLINE", "RAM_LIVE",
           "ADJACENT", "COLD_UNALIGNED", "VECTOR_PROOFS", "INLINE_DIVSS",
           "BYTE_ADD", "VECTOR_BOUNDS")


def run(path, mode="", *, warm=False, multi="1", option=None, tlb="0", share=None):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1",
               PS5_FEX_COVERAGE="0", PS5_FEX_PREFIX_POLLS="0", PS5_FEX_BANKS="1",
               PS5_FEX_MULTIBLOCK=multi, PS5_FEX_CHECKED_PLAN=str(path))
    env["PS5_FEX_FAST_TLB"] = tlb
    env["PS5_FEX_TRAIN_EDGES"] = "0"
    for name in OPTIONS:
        env["PS5_FEX_" + name] = "1" if name == option else "0"
    if share is not None:
        env.update(PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1", PS5_FEX_GUARDLIT="1",
                   PS5_FEX_FASTCUT="1", PS5_FEX_ADMIT="0", PS5_FEX_POLL_SHARE=share)
    result = subprocess.run([sys.argv[1], mode], env=env, capture_output=True, text=True)
    if result.returncode == 77:
        sys.exit(77)
    log = result.stderr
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

    # A truncated settings word or overlapping bits would produce equal
    # digests since all other inputs, including the guest PCs, are identical.
    seen = {original[:32]}
    for option in OPTIONS:
        single = Path(folder) / option
        run(single, "train", option=option)
        record = single.read_bytes()
        if record[32:] != original[32:] or record[:32] in seen:
            raise RuntimeError(f"checked plan identity collision for {option}")
        seen.add(record[:32])
        run(single, warm=True, option=option)
        run(single)
    run(Path(folder) / "RAM_INLINE", option="BYTE_ADD")
    run(Path(folder) / "RAM_LIVE", option="VECTOR_BOUNDS")

    if "--fast-tlb" in sys.argv[2:]:
        # Without RAM_INLINE the switch is inert, including for plan identity.
        run(plan, warm=True, tlb="1")
        plain = Path(folder) / "RAM_INLINE"
        fast = Path(folder) / "FAST_TLB"
        run(fast, "train", option="RAM_INLINE", tlb="1")
        run(fast, warm=True, option="RAM_INLINE", tlb="1")
        run(plain, option="RAM_INLINE", tlb="1")
        run(fast, option="RAM_INLINE")
        run(plain, warm=True, option="RAM_INLINE")
        run(fast, warm=True, option="RAM_INLINE", tlb="1")

    if "--poll-share" in sys.argv[2:]:
        plain, shared = Path(folder) / "plain", Path(folder) / "shared"
        for path, own, other in ((plain, "0", "1"), (shared, "1", "0")):
            run(path, "train", share=own)
            run(path, warm=True, share=own)
            run(path, share=other)
            run(path, warm=True, share=own)
