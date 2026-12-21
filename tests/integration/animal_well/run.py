"""Drive and verify a private Animal Well live Metal session."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import time

from audit import audit, require, wire_action
from shaders import start

# Requests are made on the next changed nonblack frame. A hold lasts 24 frames.
DEFAULT = {1900: "circle", 1910: "cross", 1920: "cross", 1930: "jump-right",
           1960: "jump-right", 1990: "jump-right", 2050: "right", 2270: "right"}


def schedule(values, frames):
    if values is None:
        return {n: action for n, action in DEFAULT.items() if n + 25 <= frames}
    actions = {}
    for value in values:
        n, _, action = value.partition(":")
        n = int(n)
        require(action in ("right", "jump-right", "left", "cross", "circle", "hold-cross", "wiggle"),
                "expected right, jump-right, left, cross, circle, hold-cross or wiggle")
        require(n > 963 and n + (2 if action in ("cross", "circle") else 24) <= frames and n not in actions,
                f"invalid action at {n}")
        actions[n] = action
    return dict(sorted(actions.items()))


def decide(root, n, action):
    frame = root / str(n)
    data = (frame / "registration.json").read_bytes()
    receipt = json.loads(data)
    require(receipt["sequence"] == n and receipt["status"] == "matched" and receipt["queue"] == 1,
            f"invalid decision receipt at {n}")
    control = frame / "step-control"
    require(not control.exists(), f"duplicate decision at {n}")
    temp = frame / "pending-control"
    with temp.open("xb") as stream:
        stream.write(f"{wire_action(action)}\n{hashlib.sha256(data).hexdigest()}\n".encode())
    temp.rename(control)


def drive(cmd, run, worker, planned, timeout):
    deadline = time.monotonic() + timeout
    actual = {}
    pending = list(planned.items())
    log = run / "live.log"
    with log.open("xb") as err, (run / "guest.json").open("xb") as out, log.open("rb") as reader:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                                start_new_session=True)
        try:
            while proc.poll() is None:
                require(time.monotonic() < deadline, "live session timed out")
                require(worker.process.poll() is None, f"shader worker stopped, see {worker.log}")
                pos = reader.tell()
                line = reader.readline()
                if not line.endswith(b"\n"):
                    reader.seek(pos)
                    time.sleep(.02)
                    continue
                if not line.startswith(b"RT_DECISION "):
                    continue
                n = int(line.split()[1])
                action = "advance"
                if pending and pending[0][0] <= n:
                    _, action = pending.pop(0)
                    actual[n] = action
                    print(n, action, flush=True)
                decide(run / "observations", n, action)
            require(proc.returncode == 0, f"ps5_live exit {proc.returncode}, see {log}")
            require(not pending, f"missed requested actions {pending}")
            return actual
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGTERM)
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
            (run / "exit.txt").write_text(f"{proc.returncode}\n")
            (run / "inputs.json").write_text(json.dumps(actual, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "image", "library", "exporter", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--frames", type=int, default=3020)
    parser.add_argument("--timeout", type=int, default=7200)
    parser.add_argument("--action", action="append", metavar="FRAME:ACTION")
    parser.add_argument("--video", action="store_true")
    parser.add_argument("--speed", type=float, default=1)
    args = parser.parse_args()
    require(args.frames >= 965 and args.timeout > 0, "need at least 965 frames and a positive timeout")
    planned = schedule(args.action, args.frames)
    os.umask(0o077)
    run = args.output.absolute()
    if args.video:
        require(0.01 <= args.speed <= 1000 and shutil.which("ffmpeg") and shutil.which("ffprobe"),
                "video requires FFmpeg, ffprobe and a speed in [0.01, 1000]")
    cmd = [args.binary.resolve(strict=True), args.image.resolve(strict=True), "--execute-launch",
           "--experimental-realtime", args.library.resolve(strict=True), "--headless-audio",
           "--realtime-gameplay", run / "observations", "--compact-readbacks",
           "--realtime-frames", str(args.frames), "--long-frame-after", "1803",
           "--realtime-samples", run / "samples"]
    run.mkdir(mode=0o700, parents=True, exist_ok=False)
    report = {"requested_frames": args.frames, "planned": planned, "passed": False}
    try:
        with start(run, args.exporter, args.cache) as worker:
            actual = drive(cmd, run, worker, planned, args.timeout)
        report.update(audit(run, args.frames, actual))
        if args.video:
            from video import export
            report["video_frames"] = export(run, run / "flow.mp4", args.speed)
        report["passed"] = True
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (run / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"Verified {args.frames} frames. See {run / 'report.json'}")


if __name__ == "__main__":
    main()
