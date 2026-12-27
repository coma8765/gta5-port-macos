"""Compare checked ARM64 and Unicorn through real scoped startup and service calls."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture = sys.argv[1:]
fex = "--experimental-fexcore"
control = "--unicorn"
env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}
timing_option = "PS5_EXPERIMENT_SCOPED_CPU_TIMING"
env.pop(timing_option, None)


def run(root, *flags, status=1, timing=False):
    launch = {**env, timing_option: "1"} if timing else env
    p = subprocess.run([live, root, "--execute-scoped", "--validate-runtime", *flags],
                       text=True, capture_output=True, timeout=180, env=launch)
    if '"reason":"backend_unqualified"' in p.stdout:
        print(p.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert p.returncode == status, (flags, p.stdout, p.stderr[-2000:])
    markers = [line for line in p.stderr.splitlines() if line.startswith("SCOPED_CPU")]
    if not timing and markers:
        raise AssertionError("unexpected scoped CPU record")
    if status == 2:
        assert "CPU_BACKEND " not in p.stderr and not p.stdout
        return
    lines = p.stderr.splitlines()
    assert ("CPU_BACKEND fexcore" if fex in flags else "CPU_BACKEND unicorn") in lines
    if fex in flags:
        stats, = [json.loads(line.split(" ", 1)[1]) for line in lines if line.startswith("FEX_STATS ")]
        assert stats["native_instructions"] > 0, stats
        print("Native instructions", stats["native_instructions"], "fallback", stats["fallback_instructions"])
    validation, = [json.loads(line) for line in lines if line.startswith('{"type":"runtime_validation"')]
    if timing:
        *milestones, row = [json.loads(s.split(" ", 1)[1]) for s in markers]
        expected = range(1_000_000, validation["service_count"] + 1, 1_000_000)
        if [m["services"] for m in milestones] != list(expected):
            raise AssertionError("missing or unexpected service milestones")
        for m in milestones:
            if (m["kind"] != "progress" or m["indexed_flips"] or m["chain_flips"] or
                    not 0 < m["engine_ns"] <= m["dispatch_ns"] <= m["elapsed_ns"] or
                    m["dispatch_ns"] + m["residual_ns"] != m["elapsed_ns"] or
                    any(m[k] > row[k] for k in m if k != "kind")):
                raise AssertionError("invalid cumulative service milestone")
        if (row["kind"] != "summary" or row["dispatches"] != validation["event"] or
                row["services"] != validation["service_count"] or
                not 0 < row["engine_ns"] <= row["dispatch_ns"] <= row["elapsed_ns"] or
                row["dispatch_ns"] + row["residual_ns"] != row["elapsed_ns"]):
            raise AssertionError("inconsistent checked FEX timing")
    return json.loads(p.stdout), validation


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "guest"
    subprocess.run([fixture, root, "300"], check=True)
    for args in [(control, fex), (fex, fex), (fex, "--checkpoint-load", "missing"),
                 ("--checkpoint-save", "unused", "--checkpoint-after-init", fex),
                 (fex, "--checkpoint-observe-from", "1")]:
        run(root, *args, status=2)
    baseline = run(root, control)
    assert baseline[0]["reason"] == "unresolved_call" and baseline[0]["service_count"] == 303
    assert baseline[1]["event"] == 304
    candidate = run(root, fex)
    assert candidate[0] == baseline[0], (candidate[0], baseline[0])
    assert candidate[1] == baseline[1], "service trace differs between checked FEX and Unicorn"
    if run(root, fex, timing=True) != candidate:
        raise AssertionError("scoped timing changed checked FEX terminal state or service history")

    # Cross the milestone and stop partway into the next interval.
    long_guest = Path(tmp) / "long"
    subprocess.run([fixture, long_guest, "1000000"], check=True)
    report, _ = run(long_guest, fex, timing=True)
    if report["service_count"] != 1_000_003 or report["reason"] != "unresolved_call":
        raise AssertionError("incorrect stop after service milestone")
