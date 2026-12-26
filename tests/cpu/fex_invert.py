"""Compare against Unicorn and verify that the intended bridge path ran."""
import os
import subprocess
import sys


def run(mode, pc=None, timing=True):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_")}
    env.update(PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_PROFIT="0", PS5_FEX_TIMING=str(int(timing)))
    if mode:
        env["PS5_FEX_EXPERIMENT_INVERT"] = mode
    if pc:
        env["PS5_FEX_INVERT_PC"] = pc
    p = subprocess.run([sys.argv[1]], env=env, text=True, stderr=subprocess.PIPE)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    rows = [line.split() for line in p.stderr.splitlines() if line.startswith("FEX_INVERT ")]
    if not mode:
        if rows:
            raise RuntimeError("unexpected activation")
        return
    if [int(r[1]) for r in rows] != list(range(1, 10)) or any(r[2] != mode for r in rows):
        raise RuntimeError(f"invalid bridge reports: {rows}")
    chunks = [int(r[3]) for r in rows]
    for row in rows:
        n, iterations, charges, ns, calls, fex_ns, checks, partials, declines = map(int, row[3:])
        if not timing and (ns or fex_ns):
            raise RuntimeError("timer active in timing-disabled run")
        if checks != (n if mode == "shadow" else 0) or charges != 15 * iterations or partials:
            raise RuntimeError(f"bad bridge accounting: {row}")
    if mode == "profile" or pc == "1700100":
        if any(chunks) or (mode == "profile" and not int(rows[-1][7])):
            raise RuntimeError(f"unexpected control behavior: {rows}")
        return
    if not chunks[0] or chunks[1] != chunks[0] or chunks[3] != chunks[2] or chunks[8] != chunks[7]:
        raise RuntimeError(f"activation, stop, mutation or cancellation regression: {chunks}")
    if (chunks[6] > chunks[5]) != (pc is None) or chunks[7] <= chunks[6]:
        raise RuntimeError(f"header discovery or filtering regression: {chunks}")
    return chunks[-1], int(rows[-1][5])


run(None)
run("profile")
run("native", "1700100")
for pc in (None, "1700000"):
    result = run("native", pc)
    if run("shadow", pc) != result or run("native", pc, timing=False) != result:
        raise RuntimeError("shadow and native work differ")
