"""Time one FEX session up to the first graphics packet, before GPU dispatch.

Use a generated graphics fixture in CI. Keep private application paths local.
Elapsed intervals include scheduling and instrumentation, not CPU cycle counts.
"""
import json
import os
import subprocess
import sys
import time


def measure(live, image):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    env["PS5_EXPERIMENT_SCOPED_CPU_TIMING"] = "1"
    start = time.perf_counter_ns()
    run = subprocess.run([live, image, "--execute-session", "--experimental-fexcore",
                          "--stop-after-first-submission", "--validate-runtime",
                          "--extended-mappings", "--scoped-seconds", "1200"],
                         env=env, text=True, capture_output=True, timeout=1320)
    wall = time.perf_counter_ns() - start
    report = json.loads(run.stdout)
    if run.returncode or report["reason"] != "submission_ready" or not report["executed"]:
        raise RuntimeError(f"Startup stopped at {report.get('reason')} (exit {run.returncode})")
    if (report["graphics_submission"] != "graphics" or report["command_words"] <= 0 or
            any(report[k] != 0 for k in ("frames", "retired_submissions", "retired_dma",
                                         "indexed_flips", "chain_flips", "worker_create_errors"))):
        raise RuntimeError("Expected one graphics packet before execution")
    lines = run.stderr.splitlines()
    if [s for s in lines if s.startswith("CPU_BACKEND ")][-1:] != ["CPU_BACKEND fexcore"]:
        raise RuntimeError("Missing FEXCore backend evidence")
    rows = [json.loads(s.split(" ", 1)[1]) for s in lines if s.startswith("SCOPED_CPU ")]
    summary, = [r for r in rows if r["kind"] == "summary"]
    if not (0 < summary["engine_ns"] <= summary["dispatch_ns"] <= summary["elapsed_ns"] <= wall
            and summary["services"] == report["service_count"] > 0):
        raise RuntimeError("Inconsistent CPU timing")
    return dict(backend="fexcore", command_words=report["command_words"],
                retired_submissions=0, frames=0, wall_ms=wall / 1e6,
                session_ms=summary["elapsed_ns"] / 1e6, engine_ms=summary["engine_ns"] / 1e6)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("Usage: python3 tools/first_submission.py BUILD/ps5_live IMAGE")
    print(json.dumps(measure(*sys.argv[1:])))
