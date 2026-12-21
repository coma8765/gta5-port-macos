"""Assert actual SIMD admission, exact exits and scalar fallbacks."""
import os
import re
import subprocess
import sys


def check(mode, args, expect, prefix="1", train="0"):
    env = dict(os.environ, PS5_FEX_PRIMARY="1", PS5_FEX_BYTE_ADD=mode, PS5_FEX_TRAIN_EDGES=train,
               PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1", PS5_FEX_PREFIX_POLLS=prefix,
               PS5_FEX_PROFIT="0", PS5_FEX_AOT_CACHE="")
    result = subprocess.run([sys.argv[1], *args], env=env, stderr=subprocess.PIPE, text=True)
    sys.stderr.write(result.stderr)
    result.check_returncode()
    counts = re.findall(r"^FEX_BYTE_ADD chunks=(\d+)$", result.stderr, re.M)
    if len(counts) != int(mode == "1" and train == "0") or any(int(x) for x in counts) != expect:
        raise RuntimeError(f"unexpected activation {mode=} {args=} {prefix=} {train=} {counts=}")


check("0", [], False)
check("1", [], False, train="1")
for prefix in ("0", "1"):
    check("1", [], True, prefix)
    check("1", ["linked"], True, prefix)
    check("1", ["reject"], False, prefix)
