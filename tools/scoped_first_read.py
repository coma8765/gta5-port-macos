"""Run private scoped startup twice, require verified guest archive reads. No game data is saved."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

def run(binary, args, env):
    return subprocess.run([binary, *args], capture_output=True, text=True, timeout=240, env=env)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("game", type=Path)
    options = parser.parse_args()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}
    env["PS5_VERIFY_ARCHIVE_READ"] = "1"
    probe = run(options.build / "ps5_inventory_probe", ["--startup", options.game], env)
    inventory = json.loads(probe.stdout)
    print(json.dumps(inventory), flush=True)
    if probe.returncode or any(inventory[k] for k in ("unresolved", "rejected_slots", "startup_issues",
                                                     "unqualified_dependencies")):
        return 2
    results = []
    for backend in ("--unicorn", "--experimental-fexcore", "--experimental-fexcore"):
        p = run(options.build / "ps5_live", [options.game, "--execute-scoped", backend, "--validate-runtime"], env)
        if p.returncode not in (0, 1) or not p.stdout:
            raise RuntimeError(f"launcher error {p.returncode}")
        report = json.loads(p.stdout)
        result = {k: report.get(k) for k in ("executed", "reason", "service_count", "nid", "return_pc")}
        fex = backend == "--experimental-fexcore"
        cpu = "fexcore" if fex else "unicorn"
        result["backend"] = cpu
        if not result["executed"] or "CPU_BACKEND " + cpu not in p.stderr.splitlines():
            raise RuntimeError(f"no verified {cpu} execution: {result['reason']}")
        if fex:
            stats, = [json.loads(line.split(" ", 1)[1]) for line in p.stderr.splitlines()
                      if line.startswith("FEX_STATS ")]
            for key in ("native_instructions", "fallback_instructions"):
                result[key] = stats[key]
            if not result["native_instructions"]:
                raise RuntimeError("no native instructions")
        event = re.search(r"^ARCHIVE_READ_VERIFIED offset=(\d+) bytes=([1-9]\d*) destination=(\d+)$",
                          p.stderr, re.MULTILINE)
        if "ARCHIVE_READ_UNVERIFIED" in p.stderr:
            raise RuntimeError("guest readback failed")
        result["archive_read"] = list(map(int, event.groups())) if event else None
        print(json.dumps(result), flush=True)
        results.append(result)
    if not all(row["archive_read"] for row in results):
        print("BLOCKED before verified guest archive read")
        return 1
    if len({tuple(row["archive_read"][:2]) for row in results}) != 1:
        print("First read ranges differ")
        return 1
    return 0

if __name__ == "__main__":
    sys.exit(main())
