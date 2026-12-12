"""Reproduce mixed runner/worker builds in a disposable tree, with inert input."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def rebuild(config):
    subprocess.run(["cmake", "-S", root, "-B", build, f"-DCMAKE_BUILD_TYPE={config}",
                    f"-DUNICORN_ROOT={unicorn}", f"-DFIXTURE_LLVM={llvm}"], check=True)
    subprocess.run(["cmake", "--build", build, "--target", "ps5_live", "--parallel", "6"],
                   check=True)
    worker = json.loads(subprocess.check_output([build / "ps5_serialized", "configuration"]))
    if worker["build"] != config:
        raise ValueError("building the live runner left a stale qualification worker")


def blocked(runner):
    proc = subprocess.run([runner, inert, "--execute"], capture_output=True, timeout=10)
    report = json.loads(proc.stdout)
    if (proc.returncode != 1 or report["reason"] != "backend_unqualified" or
            report["dispatch_count"] or report["executed"] or report["source_unchanged"] is not None):
        raise ValueError("mixed build reached input processing")


root = Path(__file__).resolve().parents[2]
unicorn, llvm, *controls = sys.argv[1:]
with tempfile.TemporaryDirectory() as scratch:
    build = Path(scratch) / "build"
    inert = Path(scratch) / "input.txt"
    inert.write_text("never execute")
    rebuild("Release")
    release_controls = set(controls) - {"ps5_serialized", "cpu_test"}
    for name in ["ps5_live", "ps5_serialized", "cpu_test", *release_controls]:
        shutil.copy2(build / name, build / (name + ".release"))
    rebuild("Debug")
    (build / "ps5_serialized").rename(build / "worker.debug")
    # Leave only the runner in Debug, exactly as in the partial-build regression.
    for name in release_controls:
        (build / (name + ".release")).replace(build / name)
    (build / "cpu_test").rename(build / "cpu.debug")
    (build / "cpu_test.release").replace(build / "cpu_test")
    (build / "ps5_serialized.release").replace(build / "ps5_serialized")
    blocked(build / "ps5_live")
    # Restore Release and exercise a stale control and worker independently.
    (build / "cpu_test").rename(build / "cpu_test.release")
    (build / "cpu.debug").replace(build / "cpu_test")
    (build / "ps5_live.release").replace(build / "ps5_live")
    blocked(build / "ps5_live")
    (build / "cpu_test.release").replace(build / "cpu_test")
    (build / "worker.debug").replace(build / "ps5_serialized")
    blocked(build / "ps5_live")
