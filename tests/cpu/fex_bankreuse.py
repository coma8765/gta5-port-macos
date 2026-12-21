"""Check fresh bank imports, learned YMM masks and sparse GPR exports."""
import os
import subprocess
import sys

for banks in (0, 1):
    for hints, dirty in ((0, 0), (1, 0), (0, 1), (1, 1)):
        env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
                   PS5_FEX_PRIMARY="1", PS5_FEX_PROFIT="0", PS5_FEX_COVERAGE="0",
                   PS5_FEX_PREFIX_POLLS="0", PS5_FEX_AOT_CACHE="", PS5_FEX_BANKS=str(banks),
                   PS5_FEX_VECTOR_HINTS=str(hints), PS5_FEX_DIRTY_GPRS=str(dirty))
        result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
        if result.returncode == 77:
            sys.exit(77)
        if result.returncode:
            sys.stderr.write(result.stderr)
            result.check_returncode()
        mode = f"{banks=} {hints=} {dirty=}"
        lines = result.stderr.splitlines()
        marker = f"FEX_BANK_REUSE vector_hints={hints} dirty_gprs={dirty}"
        if [s for s in lines if s.startswith("FEX_BANK_REUSE ")] != ([marker] if hints or dirty else []):
            raise RuntimeError(f"wrong transfer mode for {mode}")
        frames = {}
        for line in lines:
            if line.startswith("FEX_FRAME "):
                seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
                if seq in frames:
                    raise RuntimeError(f"duplicate frame {seq}")
                frames[seq] = charged, native, calls, fallback
        if set(frames) != set(range(6)) or not any(s.startswith("FEX_GUEST ") for s in lines):
            raise RuntimeError(f"missing continuous profile for {mode}")
        for seq in range(1, 6):
            charged, native, calls, fallback = (b - a for a, b in zip(frames[seq - 1], frames[seq]))
            if (charged, native, fallback) != (5, 4, 0):
                raise RuntimeError(f"{mode} {seq=} {charged=} {native=} {fallback=}")
            # Cold lazy dispatch imports YMM3 once. The second thread at the
            # same PC must get a fresh YMM3 without that internal exit.
            if seq <= 2:
                expected = 1 + (seq == 1 if hints else not banks)
                if calls != expected:
                    raise RuntimeError(f"{mode} {seq=} {calls=} {expected=}")
        print(f"bank differential passed {mode}")
