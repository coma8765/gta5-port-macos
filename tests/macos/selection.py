"""Drive the AppKit-independent controller with synthetic local images."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack


def run(test, probe, fixtures, folder):
    args = [test, probe, str(fixtures / "A"), str(fixtures / "bad")]
    control = {**os.environ, "PS5_EXPERIMENT_ARM_COLD": "0"}
    cold = {**control, "PS5_EXPERIMENT_ARM_COLD": "1"}
    static = {**control, "PS5_EXPERIMENT_ARM_STATIC": "1"}
    for name in ("A", "B"):
        image = folder / (name + " local.dat")
        image.write_bytes(pack(fixtures / name, reverse=name == "B"))
        digest = hashlib.sha256((fixtures / name / "eboot.bin").read_bytes()).hexdigest()
        cli = [probe, "inspect", image, "--json"]
        before = json.loads(subprocess.check_output(cli, env=control))
        after = json.loads(subprocess.check_output(cli, env=cold))
        if json.loads(subprocess.check_output(cli, env=static)) != after:
            raise ValueError("static selection identity differs")
        if "executable_sha256" in before or after != {**before, "executable_sha256": digest}:
            raise ValueError("CLI identity or control changed")
        args.extend([str(image), digest])
    # A stale inherited assertion must not leak into inspections or a new launch.
    cold["PS5_SELECTED_EXECUTABLE_SHA256"] = "stale"
    subprocess.run(args, env=cold, check=True, timeout=20)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(sys.argv[1], sys.argv[2], Path(sys.argv[3]), Path(tmp))
