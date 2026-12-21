"""Verify mode guards across guest handoffs at the same entry PC."""
import os
import subprocess
import sys


def sample(enabled, hints):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1",
               PS5_FEX_PROFIT="0", PS5_FEX_COVERAGE="0", PS5_FEX_AOT_CACHE="",
               PS5_FEX_BANKS="1", PS5_FEX_MULTIBLOCK="1", PS5_FEX_PREFIX_POLLS="0",
               PS5_FEX_VECTOR_HINTS=str(hints), PS5_FEX_MODE_IMPORT=str(enabled))
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    if result.stderr.splitlines().count("FEX_MODE_IMPORT 1") != enabled:
        raise RuntimeError("unexpected mode import setting")
    frames = {}
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            if seq in frames:
                raise RuntimeError(f"duplicate frame {seq}")
            frames[seq] = charged, native, fallback, calls
    if set(frames) != set(range(10)):
        raise RuntimeError("missing mode samples")
    return [tuple(b - a for a, b in zip(frames[i], frames[i+1])) for i in range(0, 10, 2)]


for hints in (0, 1):
    control, trial = sample(0, hints), sample(1, hints)
    for i, (old, new) in enumerate(zip(control, trial)):
        if old[:3] != new[:3]:
            raise RuntimeError(f"mode changed execution {hints=} {i=} {old=} {new=}")
        if i in (0, 1, 4) and new[:3] != (4, 3, 0):
            raise RuntimeError(f"native pair declined {i=} {new=}")
        if i in (1, 4) and (new[3] != 1 or old[3] <= new[3]):
            raise RuntimeError(f"warm mode exit {hints=} {i=} {old=} {new=}")
        if i in (2, 3) and (not new[2] or new[1] != (2 if i == 2 else 1)):
            raise RuntimeError(f"missing precise mode decline {i=} {new=}")
        print(f"{hints=} {i=} {old=} {new=}")
