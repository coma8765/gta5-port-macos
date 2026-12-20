"""Compare fixed post-load CPU windows in timing CSVs or live logs.

Choose a unique dispatch sequence identifying the load from a known-good trace.
--skip counts frames from its first frame to the first steady gameplay frame.
Freeze all arguments before benchmarking. Example with synthetic counts:

python3 tools/cpu_bench.py base.csv trial.csv --marker 800,90 --skip 4 \
    --frames 120 --dispatches 100 150

Inputs must start at frame 1. A sibling exit.txt is checked for live logs
when present. Without it, only window completeness is established. Dispatch
matching cannot establish guest state or visual correctness. Keep independent
correctness gates and identical instrumentation, input and runtime settings.
"""
import argparse
import csv
import json
import math
from pathlib import Path
from statistics import median

CHARGED = "guest_instructions_excl_fast_ret"
STUDY = ("calls", CHARGED, "vex_hooks", "invalid_exits", "budget_exits")
REQUIRED = ("frame", "dispatches", "unicorn_us")


def live_rows(stream):
    frames = []
    studies = {}
    for line in stream:
        if line.startswith("CPU_STUDY "):
            _, number, *values = line.split()
            index = int(number)
            if index in studies or len(values) < len(STUDY):
                raise ValueError(f"duplicate or partial CPU_STUDY {index}")
            studies[index] = dict(zip(STUDY, values))
        elif line.startswith("RT_FRAME "):
            row = json.loads(line[len("RT_FRAME "):])
            if (not isinstance(row, dict) or row.get("origin") != "live"
                    or row.get("status") != "gpu_completed"
                    or row.get("output_reused") is not False):
                raise ValueError("expected completed, fresh live frames")
            row["frame"] = row.get("sequence")
            frames.append(row)
    for row in frames:
        if studies:
            row.update(studies.pop(row["frame"], {}))
        yield row
    if studies:
        raise ValueError("CPU_STUDY without corresponding frame")


def read(path):
    with path.open(newline="") as stream:
        if path.suffix.lower() == ".csv":
            source = csv.DictReader(stream, strict=True)
        else:
            status = path.with_name("exit.txt")
            if status.exists() and status.read_text().strip() != "0":
                raise ValueError(f"{path}: unsuccessful exit")
            source = live_rows(stream)
        rows = []
        for index, raw in enumerate(source, 1):
            keys = REQUIRED + ("fast_service_returns",) + STUDY
            row = {}
            for key in keys:
                if key not in REQUIRED and key not in raw:
                    continue
                value = str(raw.get(key))
                if not value.isdecimal():
                    raise ValueError(f"{path}: invalid {key} at row {index}")
                row[key] = int(value)
            if row["frame"] != index:
                raise ValueError(f"{path}: expected frame {index}, got {row['frame']}")
            if not row["unicorn_us"] or not row["dispatches"]:
                raise ValueError(f"{path}: missing work at frame {index}")
            if rows and row.keys() != rows[0].keys():
                raise ValueError(f"{path}: inconsistent counters at frame {index}")
            rows.append(row)
    if not rows:
        raise ValueError(f"{path}: no frames")
    return rows


def window(path, marker, skip, count, low, high):
    rows = read(path)
    work = [r["dispatches"] for r in rows]
    hits = [i for i in range(len(work)) if work[i:i + len(marker)] == marker]
    if len(hits) != 1:
        raise ValueError(f"{path}: {len(hits)} load markers (intro only or ambiguous)")
    start = hits[0] + skip
    sample = rows[start:start + count]
    if len(sample) != count:
        raise ValueError(f"{path}: incomplete gameplay ({len(sample)}/{count})")
    for row in sample:
        if not low <= row["dispatches"] <= high:
            raise ValueError(f"{path}: outside gameplay band at frame {row['frame']}")
    return rows[hits[0]:start + count]


def summarize(rows):
    times = sorted(r["unicorn_us"] for r in rows)
    return {
        "first": rows[0]["frame"], "last": rows[-1]["frame"],
        "cpu_ms_median": median(times) / 1000,
        "cpu_ms_p95": times[math.ceil(.95 * len(times)) - 1] / 1000,
        "counter_medians": {k: median(r[k] for r in rows)
                            for k in rows[0] if k not in ("frame", "unicorn_us")},
    }


def compare(base, trial, marker, skip, count, low, high):
    if not marker or skip < len(marker) or count < 1 or not 0 < low <= high:
        raise ValueError("require a load marker followed by a positive gameplay window and band")
    a, b = [window(p, marker, skip, count, low, high) for p in (base, trial)]
    if a[0].keys() != b[0].keys():
        raise ValueError("different instrumentation")
    # Hook and exit counts can change with the implementation.
    checks = [k for k in ("dispatches", CHARGED) if k in a[0]]
    for left, right in zip(a, b):
        for key in checks:
            if left[key] != right[key]:
                raise ValueError(f"{key} diverged at frames {left['frame']}/{right['frame']}: "
                                 f"{left[key]} vs {right[key]}")
    return {"matched_by": checks, "frames": count,
            "baseline": summarize(a[skip:]), "candidate": summarize(b[skip:])}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--marker", required=True, type=lambda s: list(map(int, s.split(","))))
    parser.add_argument("--skip", required=True, type=int)
    parser.add_argument("--frames", required=True, type=int)
    parser.add_argument("--dispatches", required=True, type=int, nargs=2, metavar=("MIN", "MAX"))
    args = parser.parse_args()
    try:
        print(json.dumps(compare(args.baseline, args.candidate, args.marker, args.skip,
                                 args.frames, *args.dispatches), indent=2))
    except (ValueError, OSError, csv.Error) as error:
        parser.error(str(error))
