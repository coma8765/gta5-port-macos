"""Measure guest engine elapsed time between consecutive unrendered flips."""
import argparse
import csv
import json
import math
import os
from pathlib import Path
import statistics
import subprocess


def intervals(log, count):
    samples = [json.loads(line.split(" ", 1)[1]) for line in log.splitlines()
               if line.startswith("SCOPED_CPU ")]
    flips = [s for s in samples if s["kind"] == "skipped"]
    if (len(flips) != count or count < 2 or samples[-1]["kind"] != "summary"
            or any(s["kind"] not in ("skipped", "summary", "progress") for s in samples)):
        raise ValueError("Incomplete skip-draw run")
    rows = []
    for number, (a, b) in enumerate(zip(flips, flips[1:]), 2):
        guest = b["engine_ns"] - a["engine_ns"]
        wall = b["elapsed_ns"] - a["elapsed_ns"]
        if not 0 < guest <= wall or b["services"] <= a["services"]:
            raise ValueError("Invalid flip interval")
        rows.append((number, guest / 1e6, wall / 1e6))
    return rows


def report(rows, path):
    with Path(path).open("w", newline="") as out:
        writer = csv.writer(out)
        writer.writerow(("ending_flip", "guest_engine_ms", "elapsed_ms"))
        writer.writerows(rows)
    print(f"### {len(rows)} flip intervals with drawing disabled")
    print("Startup through the first flip excluded. No frames presented.\n")
    print("| ms per interval | Median | p95 | Max |\n|---|---:|---:|---:|")
    for i, label in enumerate(("Guest engine", "Elapsed"), 1):
        values = sorted(r[i] for r in rows)
        p95 = values[math.ceil(.95 * len(values)) - 1]
        print(f"| {label} | {statistics.median(values):.3f} | {p95:.3f} | {values[-1]:.3f} |")


def command(live, image, flips):
    return [live, image, "--execute-session", "--skip-draw-flips", str(flips),
            "--validate-runtime", "--extended-mappings", "--scoped-seconds", "1800"]


def completed(info, flips):
    return (info["reason"] == "skip_draw_complete" and info["executed"] is True
            and info["frames"] == 0 and info["retired_submissions"] >= flips
            and info["worker_create_errors"] == 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("live")
    parser.add_argument("image")
    parser.add_argument("--flips", type=int, default=181)
    parser.add_argument("--csv", default="flips.csv")
    args = parser.parse_args()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    run = subprocess.run(command(args.live, args.image, args.flips), env=env,
                         text=True, capture_output=True, timeout=1950)
    if not run.stdout:
        raise SystemExit(f"No session report (exit {run.returncode})")
    info = json.loads(run.stdout)
    if run.returncode or not completed(info, args.flips):
        raise SystemExit(f"Session failed ({info['reason']}, exit {run.returncode})")
    report(intervals(run.stderr, args.flips), args.csv)


if __name__ == "__main__":
    main()
