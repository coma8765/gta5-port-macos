"""Run a generated service fixture to its expected diagnostic on signed ARM64."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run_guest(build, fixture, mode, reason="unresolved_call", nid="BBBBBBBBBBB", *, iterations=1):
    script = Path(__file__).resolve().parents[2] / "tools/arm_prebuild.py"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    with tempfile.TemporaryDirectory() as folder:
        app = Path(folder) / mode
        subprocess.run([fixture, app, str(iterations), mode], check=True)
        process = subprocess.run(
            [sys.executable, "-B", script, "--build-dir", build, "--source", app,
             "--launch", "--execute-session", "--native-arm64", "--validate-runtime", "--scoped-seconds", "20"],
            text=True, capture_output=True, timeout=120, env=env)
    assert process.returncode == 1 and "ARM_STATIC_OWNER admitted=1" in process.stderr, process.stderr[-500:]
    info = json.loads(process.stdout)
    assert info["executed"] and info["reason"] == reason and not info["worker_create_errors"], info
    report, = [json.loads(s) for s in process.stderr.splitlines() if s.startswith('{"type":"runtime_validation"')]
    current = report["current"]
    assert current["nid"] == info["nid"] == nid and current["result"] is None, current
    return info, report
