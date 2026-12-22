"""Private GPU preparation regression. See shader-perf.md for fixture and timing boundaries."""
import argparse
import json
import math
from pathlib import Path
import platform
import re
from statistics import median
import subprocess
from tempfile import TemporaryDirectory

from shader_perf_aw import AW_DRAWS, run_aw
from shader_perf_pathless import run_pathless

BASELINE = Path(__file__).with_name("shader-perf-baseline.json")
# Absolute tolerances in ms prevent tiny hot lookups from dominating the gate.
TOLERANCE = {"cold_ms": 10., "persistent_ms": 1., "resident_ms": .05, "resident_p95_ms": .05}
COHORTS = ("aw", "pixel")
WORKERS = 3


def validate(rows):
    seen = set()
    has_worker = any("worker_cold_ms" in row or "worker_setup_ms" in row for row in rows)
    for row in rows:
        name = row["id"]
        if name in seen:
            raise ValueError(f"duplicate request {name}")
        seen.add(name)
        if re.fullmatch(r"pixel-[0-9]+", name):
            count = 1
        elif re.fullmatch(r"aw-[0-9]+", name):
            count = AW_DRAWS.get(int(name[3:]))
        else:
            raise ValueError(f"invalid fixture name {name}")
        if not count or count != row["draws"]:
            raise ValueError(f"draw count mismatch for {name}")
        for digest in ("input_sha256", "output_sha256"):
            if not re.fullmatch("[0-9a-f]{64}", row[digest]):
                raise ValueError(f"invalid {digest} for {name}")
        metrics = list(TOLERANCE)
        if has_worker and name.startswith("aw-"):
            metrics.extend(("worker_cold_ms", "worker_setup_ms"))
        for key in metrics:
            value = row.get(key)
            if type(value) not in (float, int) or not math.isfinite(value) or value <= 0:
                raise ValueError(f"invalid {key} for {name}")
        if row["resident_p95_ms"] < row["resident_ms"]:
            raise ValueError(f"invalid resident percentile for {name}")
    if len(seen) != 470 or not {f"aw-{i}" for i in AW_DRAWS} <= seen:
        raise ValueError("requires all 13 AW requests and 457 Pathless shaders")


def summarize(rows):
    result = {}
    for cohort in COHORTS:
        group = [r for r in rows if r["id"].startswith(cohort + "-")]
        result[cohort] = {}
        metrics = list(TOLERANCE)
        if cohort == "aw" and "worker_cold_ms" in group[0]:
            metrics.extend(("worker_cold_ms", "worker_setup_ms"))
        for key in metrics:
            values = sorted(r[key] for r in group)
            result[cohort][key] = dict(median=median(values), p95=values[math.ceil(.95*len(values))-1],
                                       maximum=values[-1])
    return result


def compare(baseline, current):
    for report in (baseline, current):
        validate(report["rows"])
    if baseline["profile"] != current["profile"]:
        raise ValueError("benchmark profile changed; record a separate platform baseline")
    expected = {r["id"]: r for r in baseline["rows"]}
    for row in current["rows"]:
        name = row["id"]
        old = expected.get(name)
        if old is None or old["input_sha256"] != row["input_sha256"]:
            raise ValueError(f"fixture identity changed for {name}")
        if old["output_sha256"] != row["output_sha256"]:
            raise ValueError(f"GPU output changed for {name}")
    before, after = (summarize(report["rows"]) for report in (baseline, current))
    failures = []
    for group in COHORTS:
        thresholds = TOLERANCE.copy()
        if "worker_cold_ms" in before[group]:
            if "worker_cold_ms" not in after[group]:
                raise ValueError("missing worker measurements")
            thresholds["worker_cold_ms"] = TOLERANCE["cold_ms"]
        for metric, floor in thresholds.items():
            for stat in ("median", "p95"):
                prev = before[group][metric][stat]
                now = after[group][metric][stat]
                if now > prev + max(.30*prev, floor):
                    failures.append(f"{group} {metric} {stat} {prev:g} -> {now:g}")
    return failures


def profile():
    hardware = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
    return {"version": 1, "hardware": hardware, "os": platform.mac_ver()[0],
            "pathless_workers": WORKERS, "resident_samples": 21}


def measure(config, project_build):
    cfg = json.loads(config.read_text())
    def path(key):
        return (config.parent / cfg[key]).resolve(strict=True)
    metal_build = path("metal_build")
    tools = {"spirv": path("spirv_bin"), "metal": path("metal_bin")}
    rows = []
    with TemporaryDirectory(prefix="shader-perf-") as tmp:
        for row in run_aw(path("aw_root"), project_build, metal_build, tools, Path(tmp)):
            rows.append(row)
            print(row["id"], "verified", flush=True)
        for row in run_pathless(path("pathless_root"), metal_build, Path(tmp), WORKERS):
            rows.append(row)
            if len(rows) % 50 == 0:
                print(f"{len(rows)}/470 verified", flush=True)
    validate(rows)
    return {"profile": profile(), "rows": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", type=Path)
    parser.add_argument("--project-build", type=Path, required=True)
    parser.add_argument("--report", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--baseline", type=Path, default=BASELINE)
    mode.add_argument("--record", action="store_true", help="write a new baseline at --report, never overwrite")
    args = parser.parse_args()
    if args.report.resolve() in {BASELINE.resolve(), args.baseline.resolve()}:
        parser.error("report must be separate from the baseline")
    if args.record and args.report.exists():
        parser.error("recording requires a new report file")
    reference = None if args.record else json.loads(args.baseline.read_text())
    result = measure(args.config, args.project_build)
    result["summary"] = summarize(result["rows"])
    with args.report.open("x" if args.record else "w") as stream:
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(json.dumps(result["summary"], indent=2))
    if reference is not None:
        regressions = compare(reference, result)
        if regressions:
            raise SystemExit("Performance regressions (ms)\n" + "\n".join(regressions))
    print("Verified all 470 requests")


if __name__ == "__main__":
    main()
