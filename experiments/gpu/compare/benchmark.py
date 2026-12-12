"""Compare fresh processes in alternating order. A failed check yields no selection."""
import json
import statistics
import subprocess
import sys


def run(binary, mode):
    proc = subprocess.run([binary, "--" + mode], stdout=subprocess.PIPE, text=True, timeout=90)
    if proc.returncode == 77:
        sys.exit(77)
    proc.check_returncode()
    return proc.stdout


def benchmark(binary):
    run(binary, "verify")
    routes = ("metal", "moltenvk")
    results = {name: [] for name in routes}
    devices = set()
    for order in (routes, routes[::-1]) * 2:
        for name in order:
            row = json.loads(run(binary, name))
            if (row["backend"] != name or row["draws"] != 1000 or row["warmup"] != 20
                    or row["last_fence"] != 1020 or not 0 < row["p50_ms"] <= row["p95_ms"]):
                raise ValueError("invalid measurement")
            devices.add(row["device"])
            results[name].append(row)
    if len(devices) != 1:
        raise ValueError("different devices")
    metrics = ("first_render_ms", "first_pipeline_ms", "p50_ms", "p95_ms", "peak_rss_bytes")
    medians = {name: {key: statistics.median(row[key] for row in rows) for key in metrics}
               for name, rows in results.items()}
    p95 = {name: values["p95_ms"] for name, values in medians.items()}
    budget = 16.67
    if min(p95.values()) > budget:
        choice = None
    elif max(p95.values()) <= budget and max(p95.values()) <= min(p95.values()) * 1.1:
        choice = "metal"  # Smaller implementation for this experiment.
    else:
        choice = min(p95, key=p95.get)
    return {"schema_version": 1, "scope": "synthetic_rgba8_32x32", "verified": True,
            "budget_ms": budget, "selected": choice, "medians": medians, "runs": results}


if __name__ == "__main__":
    print(json.dumps(benchmark(sys.argv[1]), indent=2, allow_nan=False))
