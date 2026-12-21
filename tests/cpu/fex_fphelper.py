"""Differential guard exits. Account helpers separately from FEX native work."""
import os
import subprocess
import sys

for enabled in ("0", "1"):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_AOT_CACHE="", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_FP_HELPER=enabled)
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
    if result.returncode == 77:
        sys.exit(77)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()

    frames, cases = {}, {}
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            row = list(map(int, line.split()[1:]))
            frames[row[0]] = row[1], row[2], row[19], row[21]
        if line.startswith("FPHELPER_CASE "):
            _, seq, name, helpers, refused = line.split()
            cases[int(seq)] = name, int(helpers), int(refused)
    # Existing probes, three encodings per exceptional quotient, then
    # a linked divide pair, a fault on the second read and a mode rejection.
    if set(cases) != set(range(0, 2 * (19 + 3 * 23 + 3), 2)):
        raise RuntimeError("missing helper cases")
    for encoding in ("div_base", "div_sib", "div_alias"):
        if sum(case[0] == encoding for case in cases.values()) != 23:
            raise RuntimeError(f"incomplete {encoding} coverage")
    for seq, (name, helpers, refused) in cases.items():
        cost, native, fallback, count = (b-a for a, b in zip(frames[seq], frames[seq+1]))
        if enabled == "0":
            if count or not fallback:
                raise RuntimeError(f"{name} expected original fallback")
        elif count != helpers or fallback != refused or native != 2 or (
                name != "fault" and cost != 3 + helpers + refused):
            raise RuntimeError(f"{name} {cost=} {native=} {fallback=} {count=}")
