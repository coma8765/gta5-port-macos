"""Require checked native retirement, exact refunds and ARM64 lowering evidence."""
import os
import re
import subprocess
import sys

for enabled, primary, prefix, fast, direct in (
        (0, 1, 1, 1, 0), (1, 0, 0, 0, 0), (1, 1, 0, 0, 0),
        (1, 1, 1, 0, 0), (1, 1, 1, 1, 0), (1, 1, 1, 1, 1)):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_DIRECT_PAGE=str(direct), PS5_FEX_ADMIT="0",
               PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_PRIMARY=str(primary), PS5_FEX_PREFIX_POLLS=str(prefix),
               PS5_FEX_FAST_GUARDS=str(fast), PS5_FEX_BUDGETREG=str(fast),
               PS5_FEX_RANGE_REUSE=str(fast), PS5_FEX_RAM_INLINE=str(enabled))
    verify = "--fast-tlb" in sys.argv[2:]
    if verify:
        env["PS5_FEX_FAST_TLB"] = "1"
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    lines = result.stderr.splitlines()
    if verify:
        if lines.count("FEX_FAST_TLB 1") != enabled:
            raise RuntimeError(f"unexpected fast TLB activation {enabled=} {direct=}")
        control = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, check=True,
                                 env=dict(env, PS5_FEX_FAST_TLB="0"))
        def work(log):
            # Sequence, charged, native, calls, mixed dispatches, actual
            # fallback calls, FP instructions, services and direct jumps.
            fields = (1, 2, 3, 4, 6, 20, 22, 23, 24)
            return [tuple(int(row.split()[i]) for i in fields)
                    for row in log.splitlines() if row.startswith("FEX_FRAME ")]
        if "FEX_FAST_TLB" in control.stderr or work(control.stderr) != work(result.stderr):
            raise RuntimeError("unexpected control activation or changed guest work")
    sites = [int(s.split()[1]) for s in lines if s.startswith("FEX_RAM_INLINE ")]
    if (enabled and (len(sites) != 1 or sites[0] < 8)) or (not enabled and any(sites)):
        raise RuntimeError(f"unexpected inline translation count {sites}, {enabled=}")
    mirrors = re.findall(r"^FEX_DIRECT_PAGE stack=(\d+) data=(\d+)$", result.stderr, re.M)
    if len(mirrors) != direct or any(not int(n) for pair in mirrors for n in pair):
        raise RuntimeError(f"unexpected direct-page translations {mirrors}, {direct=}")
    frames = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            if seq in frames:
                raise RuntimeError(f"duplicate frame {seq}")
            frames[seq] = charged, native, fallback
    expected = (5, 3, 5, 1, 2, 2, 1, 2, 1, 1, 2, 4, 3, 4)
    if set(frames) != set(range(2 * len(expected))):
        raise RuntimeError("missing RAM profiles")
    for i, count in enumerate(expected):
        delta = tuple(b - a for a, b in zip(frames[2*i], frames[2*i+1]))
        if delta[1] != count or (i in (0, 2, 5, 7, 10, 11, 13) and delta != (count + 1, count, 0)):
            raise RuntimeError(f"case {i} {enabled=} {primary=} {prefix=} {fast=} got {delta}")
    print(f"{enabled=} {primary=} {prefix=} {fast=} {direct=} translated sites={sum(sites)}")
