"""Full serialized run, separate from CTest. Usage: python3 tests/cpu/serialized.py build"""
import json
import math
from pathlib import Path
import subprocess
import sys
import time


def duration(value):
    if type(value) not in (float, int) or not math.isfinite(value) or value < 0:
        raise ValueError("invalid duration")
    return value


def measure(build):
    report = dict(schema_version=1, track="cpu", backend="unicorn", mode="serialized",
                  scope="synthetic_diagnostic", status="fail", reason="worker_failed",
                  last_stage="none")

    def run(target, *args, timeout=10):
        return subprocess.check_output([build / target, *args], timeout=timeout)

    def benchmark(command, mode, contexts):
        result = json.loads(run("ps5_serialized", command, timeout=180))
        batches = result["batches"]
        if result["mode"] != mode or result["contexts"] != contexts or len(batches) != 3:
            raise ValueError("unexpected benchmark mode or batch count")
        duration(result["service_batch_us"])
        for batch in batches:
            switches = batch["switches"]
            if type(switches) is not int or (switches != 0 if contexts == 1 else switches < 2000):
                raise ValueError("invalid switch count")
            if duration(batch["p50_ms"]) > duration(batch["p95_ms"]):
                raise ValueError("inverted percentiles")
        worst = max(batch["p95_ms"] for batch in batches)
        result.update(worst_p95_ms=worst, timing="within_target" if worst <= 10 else
                      "profile" if worst <= 16.67 else "over_budget")
        return result

    try:
        cold = []
        for _ in range(20):
            start = time.monotonic_ns()
            run("ps5_serialized", "smoke")
            cold.append(duration((time.monotonic_ns() - start) / 1e6))
        report.update(cold_launches=len(cold), cold_p95_ms=sorted(cold)[18],
                      last_stage="cold_launches_complete")

        latency = []
        for _ in range(100):
            result = json.loads(run("cpu_test"))
            if result["contexts_started"] != 2 or duration(result["cancellation_ms"]) > 100:
                raise ValueError("invalid cancellation result")
            latency.append(result["cancellation_ms"])
        report.update(cancellations=len(latency), cancellation_contexts=2,
                      max_cancellation_ms=max(latency), last_stage="cancellations_complete")

        for seed in range(100):
            report["failing_seed"] = seed
            run("ps5_serialized", str(seed))
        del report["failing_seed"]
        report.update(first_seed=0, last_seed=99, seed_count=100, locked_increments_per_seed=200000,
                      payload=12345, tls=[101, 102], last_stage="scheduling_complete")
        report["baseline"] = benchmark("bench", "single", 1)
        report["last_stage"] = "baseline_complete"
        pair = benchmark("bench-pair", "serialized_pair", 2)
        report.update(benchmark=pair, worst_p95_ms=pair["worst_p95_ms"], timing=pair["timing"],
                      status="pass", reason="ok", last_stage="benchmark_complete")
    except FileNotFoundError:
        report.update(status="blocked", reason="missing_worker")
    except PermissionError:
        report.update(status="blocked", reason="worker_unavailable")
    except subprocess.CalledProcessError as error:
        if error.returncode == 77:
            report.update(status="blocked", reason="host_unavailable")
        report["worker_exit"] = error.returncode
    except subprocess.TimeoutExpired:
        report.update(reason="worker_timeout")
    except (ValueError, KeyError, TypeError, OverflowError):
        report.update(reason="invalid_worker_result")
    except OSError:
        report.update(status="blocked", reason="worker_unavailable")
    return report


if __name__ == "__main__":
    result = measure(Path(sys.argv[1]).resolve())
    print(json.dumps(result, indent=2))
    sys.exit({"pass": 0, "blocked": 77, "fail": 1}[result["status"]])
