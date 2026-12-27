"""Optional private path-routing regression. Requires local guest and shader inputs."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def check(condition, reason):
    if not condition:
        raise SystemExit(reason)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "image", "library", "application", "store", "checkpoint"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--frames", type=int, default=965)
    args = parser.parse_args()
    check(args.frames > 0, "expected a positive frame count")
    binary = args.binary.resolve(strict=True)
    digest = hashlib.sha256(binary.read_bytes()).digest()

    def launch(source, *options):
        check(hashlib.sha256(binary.read_bytes()).digest() == digest, "launcher changed")
        run = subprocess.run([binary, source, "--auto", *options], stdout=subprocess.PIPE,
                             timeout=1800, check=False)
        report = json.loads(run.stdout)
        check(run.returncode == 0, report["reason"])
        return report

    def realtime():
        report = launch(args.image, "--shader-library", args.library.resolve(strict=True),
                        "--headless-audio", "--realtime-frames", str(args.frames))
        check(report["reason"] == "live_frame_limit" and report["source_unchanged"]
              and report["submissions_returned"] == args.frames, "incomplete live run")
        print(f"Live submissions returned {args.frames}", flush=True)

    realtime()
    with tempfile.TemporaryDirectory() as scratch:
        frame = Path(scratch) / "display.ppm"
        report = launch(args.application, "--extended-mappings", "--shader-store",
                        args.store.resolve(strict=True), "--checkpoint-load", args.checkpoint,
                        "--capture-varied-flip", frame)
        check(report["reason"] == "varied_flip_saved" and report["varied_flip_detected"]
              and frame.stat().st_size > 0, "missing varied display")
        check(report["shared_indexed_flips_this_run"] > 0
              and report["specialized_indexed_attempts_this_run"] == 0,
              "shared renderer coverage failed")
        print("Shared display captured without compatibility attempts", flush=True)
    realtime()
    check(hashlib.sha256(binary.read_bytes()).digest() == digest, "launcher changed")


if __name__ == "__main__":
    main()
