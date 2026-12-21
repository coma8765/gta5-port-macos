"""Check deferred publication against Unicorn and bound independent host transitions."""
import os
import subprocess
import sys

names = ("warm_load", "warm_store", "split_load", "split_store",
         "independent", "adjacent", "poll", "ack", "dependent")
for enabled in ("0", "1"):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1", PS5_FEX_PRIMARY="1",
               PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_GPU_PAGES=enabled)
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()

    cases, frames = [], {}
    for line in result.stderr.splitlines():
        if line.startswith("PENDING_CASE "):
            _, seq, name = line.split()
            cases.append((int(seq), name))
        if line.startswith("FEX_FRAME "):
            row = list(map(int, line.split()[1:]))
            if row[0] in frames:
                raise RuntimeError("duplicate pending GPU frame")
            frames[row[0]] = row[1], row[2], row[3], row[19]
    if cases != [(2*i, name) for i, name in enumerate(names)] or set(frames) != set(range(2*len(names))):
        raise RuntimeError("incomplete pending GPU profiles")
    for seq, name in cases:
        charged, native, calls, resumes = (b-a for a, b in zip(frames[seq], frames[seq+1]))
        if name == "independent":
            # A 64-instruction memory stream plus INT3 must not bounce to
            # Unicorn per instruction while unrelated GPU pages are pending.
            ok = charged == 65 and ((native == 64 and 0 < calls <= 8 and resumes == 0)
                                    if enabled == "1" else (native == 0 and resumes > 0))
        else:
            ok = charged == 2 and native == 0 and resumes > 0
        if not ok:
            raise RuntimeError(f"{enabled=} {name=} {charged=} {native=} {calls=} {resumes=}")
