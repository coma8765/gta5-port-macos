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
    default = {k: v for k, v in os.environ.items() if k not in
               ("PS5_EXPERIMENT_ARM_COLD", "PS5_EXPERIMENT_ARM_STATIC", "PS5_SELECTED_EXECUTABLE_SHA256")}
    control = {**default, "PS5_EXPERIMENT_ARM_COLD": "0"}
    cold = {**control, "PS5_EXPERIMENT_ARM_COLD": "1"}
    static = {**control, "PS5_EXPERIMENT_ARM_STATIC": "1"}
    for name in ("A", "B"):
        image = folder / (name + " local.dat")
        image.write_bytes(pack(fixtures / name, reverse=name == "B"))
        digest = hashlib.sha256((fixtures / name / "eboot.bin").read_bytes()).hexdigest()
        cli = [probe, "inspect", image, "--json"]
        before = json.loads(subprocess.check_output(cli, env=control))
        if "executable_sha256" in before:
            raise ValueError("cold-off inspection control changed")
        for env in (default, cold, static):
            after = json.loads(subprocess.check_output(cli, env=env))
            if after != {**before, "executable_sha256": digest}:
                raise ValueError("inspection did not pin the selected entry")
        args.extend([str(image), digest])
    # A stale inherited assertion must not leak into inspections or a new launch.
    for env in (default, cold):
        subprocess.run(args, env={**env, "PS5_SELECTED_EXECUTABLE_SHA256": "stale"},
                       check=True, timeout=20)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(sys.argv[1], sys.argv[2], Path(sys.argv[3]), Path(tmp))
