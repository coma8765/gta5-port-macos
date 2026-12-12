"""Full serialized run, separate from CTest. Usage: python3 tests/cpu/serialized.py build"""
import json
from pathlib import Path
import subprocess
import sys
import time

build = Path(sys.argv[1]).resolve()


def run(target, *args, timeout=10):
    return subprocess.check_output([build / target, *args], timeout=timeout)


report = dict(schema_version=1, track="cpu", backend="unicorn", mode="serialized",
              scope="synthetic_diagnostic", status="fail")
try:
    cold = []
    for _ in range(20):
        start = time.monotonic_ns()
        run("ps5_serialized", "smoke")
        cold.append((time.monotonic_ns() - start) / 1e6)
    report.update(cold_launches=len(cold), cold_p95_ms=sorted(cold)[18])

    latency = [json.loads(run("cpu_test"))["cancellation_ms"] for _ in range(100)]
    report.update(cancellations=len(latency), max_cancellation_ms=max(latency))

    for seed in range(100):
        report["failing_seed"] = seed
        run("ps5_serialized", str(seed))
    del report["failing_seed"]
    report.update(first_seed=0, last_seed=99, seed_count=100, locked_increments_per_seed=200000,
                  payload=12345, tls=[101, 102])
    benchmark = json.loads(run("ps5_serialized", "bench", timeout=180))
    worst = max(batch["p95_ms"] for batch in benchmark["batches"])
    report.update(benchmark=benchmark, worst_p95_ms=worst,
                  timing="within_target" if worst <= 10 else
                         "profile" if worst <= 16.67 else "over_budget",
                  status="pass", last_stage="benchmark_complete")
finally:
    print(json.dumps(report, indent=2))
