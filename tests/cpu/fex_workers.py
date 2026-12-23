"""Check host affinity and activation independently of guest register results."""
import os
import re
import subprocess
import sys

env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_FEX_")}
for key in ("CONTINUOUS", "PRIMARY", "MULTIBLOCK", "FAST_GUARDS", "PREFIX_POLLS",
            "BUDGETREG", "REGCUT", "FASTCUT", "CUTMASK", "ENTRY_FAST", "GPU_PAGES"):
    env["PS5_FEX_" + key] = "1"
for enabled in ("0", "1"):
    env["PS5_FEX_THREAD_WORKERS"] = enabled
    result = subprocess.run([sys.argv[1]], env=env, text=True, stderr=subprocess.PIPE, timeout=12)
    if result.returncode:
        sys.stderr.write(result.stderr)
        if result.returncode == 77:
            sys.exit(77)
        result.check_returncode()
    markers = re.findall(r"^FEX_THREAD_WORKERS guests=(\d+) inline=(\d+) handed=(\d+) arms=(\d+) expired=(\d+)$",
                         result.stderr, re.M)
    ids = re.findall(r"^FEX_WORKER_ID guest=(\d+) host=(\d+) visits=(\d+)$", result.stderr, re.M)
    if enabled == "0":
        if markers or ids:
            raise RuntimeError("workers active without opt-in")
        continue
    if len(markers) != 1 or any(int(n) < 1 for n in markers[0]) or int(markers[0][0]) != 3:
        raise RuntimeError(f"wrong worker counters {markers}")
    if (len(ids) != 3 or {int(g) for g, _, _ in ids} != {0, 1, 2} or
            len({h for _, h, _ in ids}) != 3 or any(int(h) == 0 or int(n) < 2 for _, h, n in ids)):
        raise RuntimeError(f"unexpected worker affinity {ids}")
    frames = [line.split() for line in result.stderr.splitlines() if line.startswith("FEX_FRAME ")]
    if len(frames) != 2 or int(frames[1][3]) <= int(frames[0][3]):
        raise RuntimeError("expected native guest work")
