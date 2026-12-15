"""Generated worker argument checks and opt-in display probe."""
import json
import math
import subprocess
import sys


def arguments(executable):
    for flags in [
        ["--generated-unknown"],
        ["--generated-interactive", "--audio", "--audio"],
        ["--generated-interactive", "--execute-launch"],
        ["--generated-probe", "--audio"],
        ["--generated-probe", "--hud", "--hud"],
    ]:
        result = subprocess.run([executable, *flags], stdout=subprocess.PIPE, timeout=5)
        if result.returncode != 2 or result.stdout:
            raise RuntimeError(f"unexpected response for {flags}: {result}")


def launch(executable, *flags, timeout=25):
    label = " ".join(flags)
    print(f"Running {label}", flush=True)
    try:
        result = subprocess.run([executable, *flags], capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(f"{label} timed out after {timeout}s, stdout={exc.stdout!r}, "
                           f"stderr={exc.stderr!r}") from exc

    if result.returncode == 77:
        print(f"Skipped {label}, display or Metal unavailable: {result.stdout!r}", file=sys.stderr)
        sys.exit(77)
    try:
        report = json.loads(result.stdout)
        if result.returncode or not isinstance(report, dict) or report["status"] != "pass":
            raise ValueError("failed worker")
        if report["source"] != "generated" or report["executed"] is not False:
            raise ValueError("unexpected workload")
        if report["hud"] is not ("--hud" in flags) or report["audio"] != "off":
            raise ValueError("unexpected options")
        counts = ("errors", "submitted", "completed", "presented", "dropped", "restarts")
        if any(type(report[k]) is not int or report[k] < 0 for k in counts):
            raise ValueError("invalid counter")
        retired = report["presented"] + report["dropped"]
        if report["errors"] or not report["submitted"] >= report["completed"] >= retired:
            raise ValueError("invalid completion counts")
        outstanding = report["submitted"] - retired
        if not 0 <= outstanding <= 2:
            raise ValueError("invalid in-flight count")
        times = [report[name] for name in ("median_ms", "p95_ms", "p99_ms")]
        if sorted(times) != times or not all(type(x) in (int, float) and math.isfinite(x) and x > 0
                                            for x in [*times, report["fps"]]):
            raise ValueError("invalid frame timing")
        if "--smoke-interactive" in flags and b"generated_scene_cancelled_restarting" not in result.stderr:
            raise ValueError("no cancellation before restart")
    except (KeyError, TypeError, ValueError, OverflowError) as exc:
        raise RuntimeError(f"{label} exit={result.returncode} stdout={result.stdout!r} "
                           f"stderr={result.stderr!r}") from exc
    print(report, flush=True)
    return report


def probe(executable, *flags):
    launcher = "--smoke-interactive" in flags
    report = launch(executable, *flags, timeout=60 if launcher else 25)
    if (report["reason"] != "probe_complete" or report["presented"] != 120 or
            report["restarts"] or not all(report[k] is True for k in ("moved", "action", "released", "controller_resume"))):
        raise RuntimeError(f"missing generated presentation or input transition: {report}")


if __name__ == "__main__":
    if sys.argv[2:] == ["--arguments"]:
        arguments(sys.argv[1])
    elif sys.argv[2:] == ["--desktop"]:
        for options in ([], ["--hud"], []):
            probe(sys.argv[1], "--generated-probe", *options)
        probe(sys.argv[1], "--smoke-interactive")
    else:
        probe(sys.argv[1], "--generated-probe")
