"""Time one native ARM64 session up to the first graphics packet, before GPU dispatch.

Use a generated graphics fixture in CI. Keep private application paths local.
Elapsed intervals include scheduling and instrumentation, not CPU cycle counts.
"""
import argparse
import json
import os
import subprocess
import time

from ssh_bench import native_log


def measure(live, image, *, native=False, verify_jit_refusal=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    env["PS5_EXPERIMENT_SCOPED_CPU_TIMING"] = "1"
    start = time.perf_counter_ns()
    run = subprocess.run([live, image, "--execute-session", "--native-arm64",
                          "--stop-after-first-submission", "--validate-runtime",
                          "--extended-mappings", "--scoped-seconds", "1200"],
                         env=env, text=True, capture_output=True, timeout=1320)
    wall = time.perf_counter_ns() - start
    report = json.loads(run.stdout)
    # Hosted macOS VMs may lack native JIT protection. Verify the packaged
    # launcher refuses execution there, without counting that as a timing.
    if verify_jit_refusal and run.returncode == 1 and (
            "ARM_COLD_UNAVAILABLE jit_write_protection_unsupported" in run.stderr.splitlines()
            and report["reason"] == "arm_runtime_unavailable" and report["executed"] is False
            and report["service_count"] == 0):
        return dict(status="unavailable", reason="jit_write_protection_unsupported", executed=False)
    if run.returncode or report["reason"] != "submission_ready" or not report["executed"]:
        raise RuntimeError(f"Startup stopped at {report.get('reason')} (exit {run.returncode})")
    if (report["graphics_submission"] != "graphics" or report["command_words"] <= 0 or
            any(report[k] != 0 for k in ("frames", "retired_submissions", "retired_dma",
                                         "indexed_flips", "chain_flips", "worker_create_errors"))):
        raise RuntimeError("Expected one graphics packet before execution")
    lines = native_log(run.stderr)
    rows = [json.loads(s.split(" ", 1)[1]) for s in lines if s.startswith("SCOPED_CPU ")]
    summary, = [r for r in rows if r["kind"] == "summary"]
    if not (0 < summary["engine_ns"] <= summary["dispatch_ns"] <= summary["elapsed_ns"] <= wall
            and summary["services"] == report["service_count"] > 0):
        raise RuntimeError("Inconsistent CPU timing")
    result = dict(backend="native-arm64", command_words=report["command_words"],
                retired_submissions=0, frames=0, wall_ms=wall / 1e6,
                session_ms=summary["elapsed_ns"] / 1e6, engine_ms=summary["engine_ns"] / 1e6)
    if native:
        from skip_draw import require_native
        result.update(require_native(run.stderr, 0))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("live")
    parser.add_argument("image")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--native-arm64", action="store_true", help="also measure precompiled instructions")
    mode.add_argument("--verify-jit-refusal", action="store_true", help="verify rejection on VMs without JIT protection")
    args = parser.parse_args()
    print(json.dumps(measure(args.live, args.image, native=args.native_arm64,
                             verify_jit_refusal=args.verify_jit_refusal)))
