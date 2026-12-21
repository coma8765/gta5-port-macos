"""Require both checked TEST lowerings and native retirement across cuts."""
import os
import subprocess
import sys

for enabled in ("0", "1"):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_FAST_GUARDS="1", PS5_FEX_BUDGETREG="1",
               PS5_FEX_PROFIT="0", PS5_FEX_AOT_CACHE="", PS5_FEX_FUSE_TEST=enabled)
    run = subprocess.run([sys.argv[1]], env=env, text=True, stderr=subprocess.PIPE)
    if run.returncode == 77:
        sys.exit(77)
    if run.returncode:
        sys.stderr.write(run.stderr)
        run.check_returncode()
    lines = run.stderr.splitlines()
    for form in ("self", "memory"):
        if lines.count(f"FEX_FUSE_TEST {form}") != int(enabled):
            raise RuntimeError(f"unexpected TEST lowering {form=} {enabled=}")
    frames = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            frames[seq] = charged, native, calls, fallback
    if set(frames) != set(range(112)):
        raise RuntimeError("missing TEST cases")
    for i in range(0, len(frames), 2):
        charged, native, calls, fallback = (b-a for a, b in zip(frames[i], frames[i+1]))
        if (charged, native, fallback) != (4, 4, 0) or not calls:
            raise RuntimeError(f"{enabled=} {i=} {charged=} {native=} {calls=} {fallback=}")
