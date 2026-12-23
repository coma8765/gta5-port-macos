"""Check admission and compile-time guard elision independently of guest charges."""
import os
import subprocess
import sys

# Exercise ordinary block reservations and both primary polling strategies.
for primary, prefix in ((0, 0), (1, 0), (1, 1)):
    for reuse in (0, 1):
        # This fixture counts reconstruction from secondary 4 KiB TLB slots.
        # Host windows bypass those slots and have their own exact-count test.
        env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
                   PS5_FEX_HOST_RAM="0", PS5_FEX_HOST_RAM_COUNTS="0",
                   PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
                   PS5_FEX_PRIMARY=str(primary), PS5_FEX_PREFIX_POLLS=str(prefix),
                   PS5_FEX_RANGE_REUSE=str(reuse))
        result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
        if result.returncode == 77:
            sys.exit(77)
        if result.returncode:
            sys.stderr.write(result.stderr)
            result.check_returncode()

        frames = {}
        lines = result.stderr.splitlines()
        if lines.count("FEX_PREFIX_POLLS 1") != prefix:
            raise RuntimeError("unexpected prefix poll policy")
        for line in lines:
            if line.startswith("FEX_FRAME "):
                seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
                if seq in frames:
                    raise RuntimeError(f"duplicate frame {seq}")
                frames[seq] = charged, native, fallback
        if set(frames) != set(range(34)):
            raise RuntimeError("missing range profiles")
        for i, count in enumerate((2, 3, 2, 2, 3, 3, 2, 2)):
            got = tuple(b - a for a, b in zip(frames[2*i], frames[2*i+1]))
            if got != (count + 1, count, 0):
                raise RuntimeError(f"case {i} {primary=} {prefix=} {reuse=} got {got}")
        # No faulting instruction may be counted as a native retirement.
        for i, retired in enumerate((1, 1, 1, 1, 2, 2, 2, 1), 8):
            if frames[2*i+1][1] - frames[2*i][1] != retired:
                raise RuntimeError(f"incorrect fault refund in case {i}")
        if frames[33][1] - frames[32][1] != 1:
            raise RuntimeError("unaligned CMOV must retain its guard")
        counts = [int(s.split()[1]) for s in lines if s.startswith("FEX_RANGE_REUSE ")]
        if (reuse and (len(counts) != 1 or counts[0] < 7)) or (not reuse and any(counts)):
            raise RuntimeError(f"{primary=} {prefix=} {reuse=} unexpected elisions {counts}")
        print(f"{primary=} {prefix=} {reuse=} compiled elisions={sum(counts)}")
