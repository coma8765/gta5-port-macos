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
PHASES = ("spirv_translate", "metal_compile", "metal_link", "pipeline")
PHASE_KEYS = ["retained_pipeline"] + [f"{mode}_{phase}" for mode in ("cold", "worker") for phase in PHASES]


def valid_time(value):
    return type(value) in (float, int) and math.isfinite(value) and value > 0


def validate_phases(row):
    samples = row.get("phases_ms")
    if not isinstance(samples, dict) or samples.keys() != set(PHASE_KEYS):
        raise ValueError(f"incorrect phase measurements for {row['id']}")
    for key, values in samples.items():
        if not isinstance(values, list) or not values or not all(map(valid_time, values)):
            raise ValueError(f"invalid {key} measurements for {row['id']}")
        if key.endswith("_pipeline") and len(values) != row["draws"]:
            raise ValueError(f"incomplete {key} measurements for {row['id']}")
    for phase in PHASES:
        if len(samples["cold_" + phase]) != len(samples["worker_" + phase]):
            raise ValueError(f"{phase} sample count changed for {row['id']}")


def validate(rows):
    seen = set()
    has_guest = any(row.get("guest_export_ms") is not None for row in rows)
    has_phases = any("phases_ms" in row for row in rows)
    has_worker = has_phases or any("worker_cold_ms" in row or "worker_setup_ms" in row for row in rows)
    setup = None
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
        if has_guest and name.startswith("aw-"):
            metrics.append("guest_export_ms")
        if has_worker and name.startswith("aw-"):
            metrics.extend(("worker_cold_ms", "worker_setup_ms"))
            if setup is not None and setup != row.get("worker_setup_ms"):
                raise ValueError("inconsistent worker_setup_ms")
            setup = row.get("worker_setup_ms")
            if has_phases:
                validate_phases(row)
        for key in metrics:
            if not valid_time(row.get(key)):
                raise ValueError(f"invalid {key} for {name}")
        if row["resident_p95_ms"] < row["resident_ms"]:
            raise ValueError(f"invalid resident percentile for {name}")
    if len(seen) != 470 or not {f"aw-{i}" for i in AW_DRAWS} <= seen:
        raise ValueError("requires all 13 AW requests and 457 Pathless shaders")


def distribution(samples):
    values = sorted(samples)
    n = len(values)
    if not n:
        return None
    return dict(count=n, median=median(values), p95=values[(95*n-1)//100], maximum=values[-1])


def summarize(rows):
    result = {}
    for cohort in COHORTS:
        group = [r for r in rows if r["id"].startswith(cohort + "-")]
        stats = {key: distribution(r[key] for r in group) for key in TOLERANCE}
        result[cohort] = stats
        if cohort != "aw":
            continue
        stats["guest_export_ms"] = distribution(r["guest_export_ms"] for r in group
                                               if r.get("guest_export_ms") is not None)
        if "worker_cold_ms" in group[0]:
            stats["worker_setup_ms"] = distribution([group[0]["worker_setup_ms"]])
            stats["worker_cold_ms"] = distribution(r["worker_cold_ms"] for r in group)
        if "phases_ms" in group[0]:
            for key in PHASE_KEYS:
                stats[key + "_ms"] = distribution(v for r in group for v in r["phases_ms"][key])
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
        if "phases_ms" in old and "phases_ms" not in row:
            raise ValueError(f"missing phase measurements for {name}")
        if old.get("guest_export_ms") is not None and row.get("guest_export_ms") is None:
            raise ValueError(f"missing guest export measurement for {name}")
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
    if "first_draw" in cfg:
        tools["first_draw"] = path("first_draw")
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
