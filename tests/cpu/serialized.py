"""Full serialized run, separate from CTest. Usage: python3 tests/cpu/serialized.py build"""
import json
import math
import platform
import re
import tempfile
import xml.etree.ElementTree as ET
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
        worst = max(report["baseline"], pair, key=lambda mode: mode["worst_p95_ms"])
        report.update(benchmark=pair, worst_p95_ms=worst["worst_p95_ms"], timing=worst["timing"],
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


CONTROLS = {"cpu_control", "runtime.startup", "runtime.indirect", "runtime.session",
            "runtime.read", "runtime.callable", "runtime.bounded", "runtime.traps",
            "loader_plan", "runtime.native_startup", "runtime.live_gate", "runtime.native_boundary",
            "runtime.live_backing", "runtime.live_limits"}


def qualify(build):
    """Require the controls from this build before assigning timing results."""
    result = dict(schema_version=1, track="cpu", backend="unicorn", mode="serialized",
                  scope="generated_only", parallel="unsupported", private_eligible=False,
                  host=dict(architecture=platform.machine(), macos=platform.mac_ver()[0]),
                  status="blocked", reason="missing_worker", last_stage="none")
    try:
        config = json.loads(subprocess.check_output([build / "ps5_serialized", "configuration"], timeout=5))
        result["configuration"] = config
        if (config["version"] != "2.1.4" or config["build"] != "Release"
                or result["host"]["architecture"] != "arm64" or not result["host"]["macos"]):
            result.update(reason="unsupported_configuration")
            return result
        result.update(last_stage="configuration_checked", reason="missing_controls")
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / "controls.xml"
            pattern = "^(" + "|".join(map(re.escape, sorted(CONTROLS))) + ")$"
            run = subprocess.run(["ctest", "--test-dir", build, "-R", pattern, "--output-junit", path],
                                 stdout=sys.stderr, timeout=120)
            checks = {}
            for case in ET.parse(path).iter("testcase"):
                status = case.attrib["status"]
                if case.find("failure") is not None or case.find("error") is not None:
                    status = "fail"
                elif status == "run" and case.find("skipped") is not None:
                    status = "skipped"
                checks[case.attrib["name"]] = status
        result["controls"] = checks
        # CTest also returns 8 for a registered executable that was never built.
        # Only excuse that exit when the report accounts for every control.
        missing_binary = (run.returncode == 8 and checks.keys() == CONTROLS
                          and "notrun" in checks.values())
        if ((run.returncode and not missing_binary)
                or any(s not in ("run", "notrun", "disabled", "skipped") for s in checks.values())):
            result.update(status="fail", reason="control_failed")
            return result
        if checks.keys() != CONTROLS or any(s != "run" for s in checks.values()):
            return result
        result.update(measure(build))
        result["scope"] = "generated_only"
        if result["status"] == "pass":
            worst = max(result[key]["worst_p95_ms"] for key in ("baseline", "benchmark"))
            result["real_time"] = ("within_target" if worst <= 10 else "profile_and_retest"
                                   if worst <= 16.67 else "over_budget")
    except (FileNotFoundError, PermissionError):
        if result["last_stage"] == "configuration_checked":
            result.update(status="fail", reason="qualification_failed")
    except (subprocess.SubprocessError, ValueError, KeyError, TypeError, ET.ParseError, OSError):
        result.update(status="fail", reason="qualification_failed")
    return result


if __name__ == "__main__":
    build = Path(sys.argv[1]).resolve()
    # The live caller passes its linked runtime ID and CMake's control list.
    # Standalone diagnostics still support the original single argument.
    def same_build():
        if len(sys.argv) == 2:
            return True
        if len(sys.argv) != 4 or not re.fullmatch(r"ps5-live-[0-9a-f]{64}", sys.argv[2]):
            return False
        try:
            marker = sys.argv[2].encode() + b"\0"
            return all(marker in (build / name).read_bytes() for name in sys.argv[3].split(":"))
        except OSError:
            return False

    if not same_build():
        sys.exit("qualification build mismatch")
    result = qualify(build)
    if not same_build():
        sys.exit("qualification build changed")
    print(json.dumps(result, indent=2))
    sys.exit({"pass": 0, "blocked": 77, "fail": 1}[result["status"]])
