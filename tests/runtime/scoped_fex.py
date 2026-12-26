"""Compare checked ARM64 and Unicorn through real scoped startup and service calls."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture = sys.argv[1:]
fex = "--experimental-fexcore"
control = "--unicorn"
env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}


def run(root, *flags, status=1):
    p = subprocess.run([live, root, "--execute-scoped", "--validate-runtime", *flags],
                       text=True, capture_output=True, timeout=180, env=env)
    if '"reason":"backend_unqualified"' in p.stdout:
        print(p.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert p.returncode == status, (flags, p.stdout, p.stderr[-2000:])
    if status == 2:
        assert "CPU_BACKEND " not in p.stderr and not p.stdout
        return
    lines = p.stderr.splitlines()
    assert ("CPU_BACKEND fexcore" if fex in flags else "CPU_BACKEND unicorn") in lines
    if fex in flags:
        stats, = [json.loads(line.split(" ", 1)[1]) for line in lines if line.startswith("FEX_STATS ")]
        assert stats["native_instructions"] > 0, stats
        print("Native instructions", stats["native_instructions"], "fallback", stats["fallback_instructions"])
    validation, = [json.loads(line) for line in lines if line.startswith('{"type":"runtime_validation"')]
    return json.loads(p.stdout), validation


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "guest"
    subprocess.run([fixture, root, "300"], check=True)
    for args in [(control, fex), (fex, fex), (fex, "--checkpoint-load", "missing"),
                 ("--checkpoint-save", "unused", "--checkpoint-after-init", fex),
                 (fex, "--checkpoint-observe-from", "1")]:
        run(root, *args, status=2)
    baseline = run(root, control)
    assert baseline[0]["reason"] == "unresolved_call" and baseline[0]["service_count"] == 303
    assert baseline[1]["event"] == 304
    candidate = run(root, fex)
    assert candidate[0] == baseline[0], (candidate[0], baseline[0])
    assert candidate[1] == baseline[1], "service trace differs between checked FEX and Unicorn"
