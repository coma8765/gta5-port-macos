"""Require actual checked ARM64 retirement in each generated suite."""
import json
import os
import subprocess
import sys

env = {k: v for k, v in os.environ.items()
       if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}
env.update(PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_AOT_CACHE="")
p = subprocess.run(sys.argv[1:], env=env, text=True, capture_output=True, timeout=55)
print(p.stdout, end="")
if p.returncode:
    print(p.stderr, file=sys.stderr)
    p.check_returncode()
stats, = [json.loads(s.split(" ", 1)[1]) for s in p.stderr.splitlines()
          if s.startswith("FEX_STATS ")]
if not stats["native_instructions"]:
    raise RuntimeError("No native ARM64 retirement")
print("Native:", stats["native_instructions"], "Fallback:", stats["fallback_instructions"])
