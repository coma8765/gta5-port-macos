"""Real launcher, generated guest, 130 worker lifetimes and checkpoint replay."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture, *extra = sys.argv[1:]
env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}


def run(*args, save=False):
    p = subprocess.run([live, guest, "--execute-scoped", "--validate-runtime", *args],
                       capture_output=True, text=True, timeout=180, env=env)
    if '"reason":"backend_unqualified"' in p.stdout:
        print(p.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert p.returncode == (0 if save else 1), (args, p.stdout, p.stderr[-1000:])
    info = json.loads(p.stdout)
    if save:
        assert info["reason"] == "checkpoint_saved" and info["workers_started"] == 80, info
        return
    assert info["reason"] == "unresolved_call" and info["nid"] == "BBBBBBBBBBB", info
    assert info["workers_started"] == info["workers_exited"] == 130 and not info["worker_create_errors"], info
    assert info["service_count"] == 263, info
    report, = [json.loads(x) for x in p.stderr.splitlines() if x.startswith('{"type":"runtime_validation"')]
    if "--experimental-fexcore" in args:
        stats, = [json.loads(x.split(" ", 1)[1]) for x in p.stderr.splitlines() if x.startswith("FEX_STATS ")]
        assert stats["native_instructions"] > 0, stats
    return info, report["current"]


with tempfile.TemporaryDirectory() as tmp:
    guest = Path(tmp) / "guest"
    state = Path(tmp) / "worker.ps5state"
    subprocess.run([fixture, guest, "130", "recycle"], check=True)
    baseline = run("--unicorn")
    # Three initial calls, 79 create/join pairs and the creation of worker 80.
    run("--unicorn", "--checkpoint-save", state, "--checkpoint-after-calls", "162", save=True)
    assert run("--unicorn", "--checkpoint-load", state) == baseline, "resume changed worker identity or progress"
    if "fex" in extra:
        assert run("--experimental-fexcore") == baseline, "FEX changed worker identity or progress"
