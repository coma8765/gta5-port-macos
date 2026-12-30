"""Measure guest engine elapsed time between consecutive unrendered flips."""
import argparse
import csv
import json
import math
import os
from pathlib import Path
import statistics
import subprocess


def require_native(log, sequence):
    """Measure generated charges after the first flip, or at first submission."""
    from arm_runtime_criteria import coverage
    lines = log.splitlines()
    start = next((i for i in reversed(range(len(lines))) if lines[i].startswith("CPU_BACKEND ")), None)
    if start is None or lines[start] != "CPU_BACKEND native-arm64":
        raise ValueError("Missing native ARM64 backend")
    records = [s for s in lines[start:] if s.startswith(("ARM_NATIVE ", "ARM_OWNER ", "FEX_FRAME "))]
    expected = range(1, sequence + 1) if sequence else (0,)
    if sequence == 1 or len(records) != 3 * len(expected):
        raise ValueError("Incomplete native ARM64 samples")
    baseline = previous = dict(total=0, precompiled=0, owner_runs=0, fex=0)
    for i, seq in enumerate(expected):
        sample = coverage([lines[start], *records[3*i:3*i+3]])
        if (sample["status"] == "unverified" or sample["sequence"] != seq or sample["rejected"]
                or any(sample[k] < previous[k] for k in baseline)
                or sample["precompiled"] - previous["precompiled"] > sample["total"] - previous["total"]):
            raise ValueError("Invalid native ARM64 sample")
        if seq == 1:
            baseline = {k: sample[k] for k in baseline}
        previous = sample
    delta = {k: previous[k] - baseline[k] for k in baseline}
    if not (delta["owner_runs"] > 0 and 0 < delta["precompiled"] <= delta["total"]):
        raise ValueError("No native ARM64 work in measured interval")
    return dict(**delta, precompiled_pct=100 * delta["precompiled"] / delta["total"])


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


def command(live, image, flips, *, native=False):
    return [live, image, "--execute-session", *(["--native-arm64"] if native else []), "--skip-draw-flips", str(flips),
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
    parser.add_argument("--native-arm64", action="store_true", help="require admitted native execution")
    args = parser.parse_args()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    run = subprocess.run(command(args.live, args.image, args.flips, native=args.native_arm64), env=env,
                         text=True, capture_output=True, timeout=1950)
    if not run.stdout:
        raise SystemExit(f"No session report (exit {run.returncode})")
    info = json.loads(run.stdout)
    if run.returncode or not completed(info, args.flips):
        raise SystemExit(f"Session failed ({info['reason']}, exit {run.returncode})")
    if args.native_arm64:
        native = require_native(run.stderr, args.flips)
        print(f"Native ARM64 · {native['precompiled_pct']:.3f}% precompiled guest charges "
              f"between measured flips · {native['owner_runs']} owner runs")
    report(intervals(run.stderr, args.flips), args.csv)


if __name__ == "__main__":
    main()
