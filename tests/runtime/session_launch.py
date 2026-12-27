"""Start independently generated ELF guests through the common session CLI."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture = sys.argv[1:]


def launch(root, iterations, *options):
    subprocess.run([fixture, root, str(iterations), *options], check=True)
    result = subprocess.run([live, root, "--execute-session", "--unicorn"],
                            capture_output=True, text=True, timeout=80)
    if '"reason":"backend_unqualified"' in result.stdout:
        print(result.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert result.returncode == 1, (result.returncode, result.stdout, result.stderr[-2000:])
    info = json.loads(result.stdout)
    assert info["executed"] and info["reason"] == "unresolved_call", info
    assert info["nid"] == "BBBBBBBBBBB" and info["return_pc"], info
    assert info["graphics_submission"] == "not_reached", info
    return info


with tempfile.TemporaryDirectory() as tmp:
    # Both guests finish CRT setup, then reach the same missing import from
    # different call sites. The second checks each worker's result in guest code.
    callbacks = launch(Path(tmp) / "callbacks", 7, "indirect")
    assert callbacks["service_count"] == 3 + 7 and not callbacks["workers_started"], callbacks
    workers = launch(Path(tmp) / "workers", 2, "recycle")
    assert workers["service_count"] == 3 + 2 * 2, workers
    assert workers["workers_started"] == workers["workers_exited"] == 2, workers
    assert workers["return_pc"] != callbacks["return_pc"], (callbacks, workers)

    for flag in ("--checkpoint-load", "--capture-submission", "--gpu-capture-dir"):
        result = subprocess.run([live, tmp, "--execute-session", "--stop-after-first-submission", flag, "unused"],
                                capture_output=True, text=True, timeout=10)
        assert result.returncode == 2 and not result.stdout, (flag, result)
