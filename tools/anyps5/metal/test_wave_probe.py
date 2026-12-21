"""Exercise the generated subgroup lane kernel and rejection paths."""
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory


def main(executable, lane, fragment):
    def run(status, *args):
        result = subprocess.run([executable, *args], text=True, capture_output=True)
        if result.returncode == 77:
            raise SystemExit(77)
        if result.returncode != status:
            raise RuntimeError((result.returncode, result.stdout, result.stderr))
        return result.stdout

    if "verified_lanes=32" not in run(0, "--self-test", lane):
        raise RuntimeError("missing complete wave32 readback")
    # A successful wave32 fixture does not establish archive wave64 support.
    with TemporaryDirectory() as tmp:
        broken = Path(tmp) / "truncated.spv"
        broken.write_bytes(Path(lane).read_bytes()[:16])
        log = run(1, lane, fragment, broken)
    for marker in ("guest=64 host=32 wave_mismatch", "expected_vertex_stage",
                   "invalid SPIR-V size"):
        if marker not in log or "dispatched_lanes=" in log:
            raise RuntimeError(log)


if __name__ == "__main__":
    main(*sys.argv[1:])
