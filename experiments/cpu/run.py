"""Run disposable workers for the Step 1B decision. Never takes guest input."""
import json
import math
import platform
import select
import signal
import subprocess
import sys
import time
from pathlib import Path

TIMEOUTS = (TimeoutError, subprocess.TimeoutExpired)


def duration(value):
    if type(value) not in (float, int) or not math.isfinite(value) or value < 0:
        raise ValueError("invalid duration")
    return value


def milliseconds(start):
    return duration((time.perf_counter() - start) * 1000)


def percentile(values, p):
    return sorted(values)[math.ceil(len(values) * p) - 1]


def receive(worker, count):
    if not select.select([worker.stdout], [], [], 5)[0]:
        worker.kill()
        raise TimeoutError("worker handshake")
    return worker.stdout.read(count)


def ipc(exe):
    with subprocess.Popen([exe, "echo"], stdin=-1, stdout=-1, bufsize=0) as worker:
        times = []
        for _ in range(101):
            start = time.perf_counter()
            worker.stdin.write(b"?")
            if receive(worker, 1) != b"!":
                raise ValueError("ipc")
            times.append(milliseconds(start))
        worker.stdin.close()
        try:
            worker.wait(timeout=5)
        except subprocess.TimeoutExpired:
            worker.kill()
            raise
        return percentile(times[1:], .5) * 1000


def cancel(exe, rosetta):
    with subprocess.Popen([exe, "spin"], stdout=-1) as worker:
        if receive(worker, 6) != b"ready\n":
            raise ValueError("spin_setup")
        start = time.perf_counter()
        if rosetta:
            time.sleep(.002)
            worker.kill()
        try:
            code = worker.wait(timeout=1)
        except subprocess.TimeoutExpired:
            worker.kill()
            return None
        return milliseconds(start) if code == (-signal.SIGKILL if rosetta else 0) else None


def compare(exe, report):
    rosetta = exe.name == "ps5_rosetta"

    def run(*args):
        return subprocess.run([exe, *args], capture_output=True, timeout=180 if "bench" in args else 5)

    failures = report["failures"] = []
    launches = []
    for _ in range(20):
        start = time.perf_counter()
        try:
            result = run("smoke")
        except TIMEOUTS:
            failures.append("cold_start")
            report["cold_start"] = "timeout"
            break
        if result.returncode == 77:
            report.update(status="blocked", reason="host_capability_unavailable")
            return
        if result.returncode:
            report.update(status="fail", reason=result.stderr.decode().strip() or "cold_start")
            return
        launches.append(milliseconds(start))
    report["cold_launches"] = len(launches)
    if launches:
        report.update(cold_p50_ms=percentile(launches, .5), cold_p95_ms=percentile(launches, .95))
    report["last_stage"] = "cold"
    try:
        report["ipc_p50_us"] = duration(ipc(exe))
    except (*TIMEOUTS, ValueError) as error:
        failures.append("ipc")
        report["ipc"] = "timeout" if isinstance(error, TIMEOUTS) else str(error)
    times = []
    try:
        for _ in range(100):
            elapsed = cancel(exe, rosetta)
            times.append(None if elapsed is None else duration(elapsed))
    except (*TIMEOUTS, ValueError) as error:
        report["cancellation"] = "timeout" if isinstance(error, TIMEOUTS) else str(error)
    report["cancel_under_100ms"] = sum(t is not None and t <= 100 for t in times)
    report["max_cancel_ms"] = max((t for t in times if t is not None), default=None)
    if report["cancel_under_100ms"] != 100:
        failures.append("cancellation")
    report["last_stage"] = "control"
    for variant in (["mapped", "linked"] if rosetta else ["mapped"]):
        args = ["linked"] if variant == "linked" else []
        checks = report[variant] = {}
        for mode in ("threads", "tls", "fault", "bench"):
            try:
                result = run(mode, *args)
            except TIMEOUTS:
                checks[mode] = "timeout"
                failures.append(f"{variant}_{mode}")
                continue
            expected = -signal.SIGSEGV if mode == "fault" and rosetta else 0
            if result.returncode != expected:
                checks[mode] = result.stderr.decode().strip() or f"exit_{result.returncode}"
                failures.append(f"{variant}_{mode}")
            elif mode == "bench":
                try:
                    sample = json.loads(result.stdout)
                    duration(sample["service_batch_us"])
                    if len(sample["batches"]) != 3:
                        raise ValueError("invalid batch count")
                    for batch in sample["batches"]:
                        if duration(batch["p50_ms"]) > duration(batch["p95_ms"]):
                            raise ValueError("inverted percentiles")
                    checks.update(sample)
                except (ValueError, KeyError, TypeError, OverflowError):
                    checks[mode] = "invalid_worker_result"
                    failures.append(f"{variant}_{mode}")
            else:
                checks[mode] = "host_sigsegv" if expected else "pass"
        if variant == "mapped" and "batches" in checks:
            if not checks.get("requested_data_match", True) or not checks.get("requested_text_match", True):
                failures.append("range_mismatch")
            p95 = max(b["p95_ms"] for b in checks["batches"])
            report["timing"] = "continue" if p95 <= 10 else "profile" if p95 <= 16.67 else "drop"
    if rosetta:
        failures.append("unmediated_host_access")
    report.update(last_stage="comparison", failures=failures,
                  status="fail" if failures else "pass",
                  reason=failures[0] if failures else "synthetic_checks_passed")


if __name__ == "__main__":
    for name in ("ps5_unicorn", "ps5_rosetta"):
        report = dict(schema_version=1, track="cpu", candidate=name,
                      status="blocked", reason="unavailable", last_stage="setup",
                      macos=platform.mac_ver()[0])
        try:
            compare(Path(sys.argv[1]) / name, report)
        except (OSError, ValueError) as error:
            unavailable = isinstance(error, OSError) and report["last_stage"] == "setup"
            report.update(status="blocked" if unavailable else "fail", reason=type(error).__name__)
        print(json.dumps(report), flush=True)
