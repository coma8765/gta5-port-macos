"""Check the default and both independent ARM64 ordered-access switches."""
import os
import subprocess
import sys


def check(loads, stores, cold):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_AOT_CACHE="", PS5_FEX_PRIMARY="0", PS5_FEX_COVERAGE="0",
               PS5_FEX_PROFIT="0", PS5_FEX_ALIGN_TRACE="1", PS5_FEX_COLD_UNALIGNED=str(cold),
               PS5_FEX_ALIGN_LOADS=str(loads), PS5_FEX_ALIGN_STORES=str(stores))
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()

    frames, cases, emitted = {}, {}, set()
    for line in result.stderr.splitlines():
        if line.startswith("FEX_ALIGN_EMIT "):
            _, direction, size = line.split()
            emitted.add((direction, int(size)))
        elif line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            if seq in frames:
                raise RuntimeError(f"duplicate frame {seq}")
            frames[seq] = charged, native, calls, fallback
        elif line.startswith("ALIGN_CASE "):
            seq, width, form, index = map(int, line.split()[1:])
            if seq in cases:
                raise RuntimeError(f"duplicate case {seq}")
            cases[seq] = width, form, index

    wanted = {(name, width) for name, enabled in (("load", loads), ("store", stores))
              if enabled for width in (2, 4, 8)}
    if ("FEX_COLD_UNALIGNED 1" in result.stderr) != bool(cold and wanted):
        raise RuntimeError("cold access path selection mismatch")
    if emitted != wanted:
        raise RuntimeError(f"ARM64 emission mismatch {wanted=} {emitted=}")
    expected = {(w, f, i) for w in (2, 4, 8) for f in range(4) for i in range(w+7)}
    if ("FEX_GUEST " not in result.stderr or set(cases.values()) != expected or
            set(cases) != set(range(0, 2*len(expected), 2)) or set(frames) != set(range(2*len(expected)))):
        raise RuntimeError("missing alignment differential cases")
    for seq, (width, form, index) in cases.items():
        charged, native, calls, fallback = (b-a for a, b in zip(frames[seq], frames[seq+1]))
        # CMP precedes the access. Cross-page spans and denied stores
        # must refund the access and leave only CMP retired by FEX.
        exit_before = index in (width+2, width+3) or (form != 0 and index in (width+4, width+5))
        if exit_before:
            ok = (native, fallback) == (1, 1)
        else:
            count = 2 + (form == 3)
            ok = (charged, native, fallback) == (count+1, count, 0)
        if not ok or calls < 1:
            raise RuntimeError(f"{loads=} {stores=} {width=} {form=} {index=} {charged=} {native=} {calls=} {fallback=}")
    print(f"{loads=} {stores=} passed {len(cases)} alignment differentials")


for load in (0, 1):
    for store in (0, 1):
        for cold in (0, 1):
            check(load, store, cold)
