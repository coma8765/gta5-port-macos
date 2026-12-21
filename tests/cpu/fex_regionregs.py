"""Exercise region register allocation across guards, branches and TLB exits."""
import os
import subprocess
import sys


def run(enabled, literal):
    env = dict(os.environ, PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="", PS5_FEX_COVERAGE="0",
               PS5_FEX_ADMIT="0", PS5_FEX_PROFIT="0", PS5_FEX_REGION_REGS=str(enabled))
    for name in ("CONTINUOUS PRIMARY MULTIBLOCK PREFIX_POLLS FAST_GUARDS BUDGETREG RANGE_REUSE "
                 "ALIGN_LOADS ALIGN_STORES LINK_REGIONS VECTOR_HINTS DIRTY_GPRS FP_HELPER JUMPMEM "
                 "ENTRY_FAST FASTCUT CHECKPAGE SINGLE_ENTRY ENTRY_LOCAL REGCUT CUTMASK RAM_INLINE "
                 "RAM_LIVE ADJACENT COLD_UNALIGNED VECTOR_PROOFS INLINE_DIVSS").split():
        env["PS5_FEX_" + name] = "1"
    env["PS5_FEX_GUARDLIT"] = str(literal)
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env, timeout=10)
    sys.stderr.write(result.stderr)
    result.check_returncode()
    frames, sites, live = [], [], []
    for line in result.stderr.splitlines():
        if line.startswith("FEX_REGION_REGS "):
            sites.append(int(line.split()[1]))
        if line.startswith("FEX_RAM_LIVE "):
            live.append(int(line.split()[1]))
        if line.startswith("FEX_FRAME "):
            seq, *row = map(int, line.split()[1:])
            if seq != len(frames):
                raise RuntimeError("missing region register interval")
            # Charged, native, calls, fallback, budgets, blocks and chained entries.
            frames.append(tuple(row[i] for i in (0, 1, 2, 4, 7, 28, 29)))
    if len(sites) != enabled or (enabled and sites[0] <= 0) or len(live) != 1 or live[0] <= 0:
        raise RuntimeError(f"wrong activation {enabled=} {literal=} {sites=} {live=}")
    if len(frames) != 5 or frames[2][:2] != (33, 27) or frames[2][-1] == 0:
        raise RuntimeError(f"missing native branch coverage {frames=}")
    return frames


for literal in (0, 1):
    if run(0, literal) != run(1, literal):
        raise RuntimeError(f"region register allocation changed retirement for {literal=}")
