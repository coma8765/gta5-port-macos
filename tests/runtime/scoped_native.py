"""Check ARM64 admission, fallback, and return to native dispatch with a generated guest."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture = sys.argv[1:]
env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}
env.pop("PS5_SELECTED_EXECUTABLE_SHA256", None)
timing_option = "PS5_EXPERIMENT_SCOPED_CPU_TIMING"
env.pop(timing_option, None)
env.pop("PS5_SERVICE_TIMING", None)


def run(root, *flags, reject=None, timing=False, replaced=False, **settings):
    if timing:
        settings[timing_option] = "1"
    p = subprocess.run([live, root, "--execute-scoped", "--validate-runtime", *flags],
                       text=True, capture_output=True, timeout=180, env={**env, **settings})
    lines = p.stderr.splitlines()
    assert "ARM_STATIC_OWNER " not in p.stderr
    markers = [line for line in lines if line.startswith("SCOPED_CPU")]
    if not timing and markers:
        raise AssertionError("unexpected scoped CPU record")
    if reject:
        assert p.returncode == 2 and f"reason={reject}" in lines, (flags, p.stdout, p.stderr[-2000:])
        assert "CPU_BACKEND " not in p.stderr and not p.stdout
        return
    if '"reason":"backend_unqualified"' in p.stdout:
        print(p.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert p.returncode == 1, (flags, p.stdout, p.stderr[-2000:])
    validation, = [json.loads(line) for line in lines if line.startswith('{"type":"runtime_validation"')]
    if replaced:
        info = json.loads(p.stdout)
        assert info["reason"] == "selected_executable_changed" and info["executed"] is False, info
        assert validation["event"] == info["service_count"] == info["fallback_calls"] == 0, validation
        assert "CPU_BACKEND " not in p.stderr and "ARM_COLD_OWNER " not in p.stderr
        return
    assert lines.count("CPU_BACKEND native-arm64") == 1, p.stderr[-2000:]
    assert lines.count("ARM_COLD_OWNER admitted=1") == 1, p.stderr[-2000:]
    assert not any(line.startswith(("CPU_BACKEND unicorn", "CPU_BACKEND fexcore")) for line in lines)
    stats, = [json.loads(line.split(" ", 1)[1]) for line in lines if line.startswith("FEX_STATS ")]
    assert stats["native_instructions"] > 0 and stats["fallback_instructions"] > 0, stats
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
            raise AssertionError("inconsistent scoped timing")
    return json.loads(p.stdout), validation


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "guest"
    subprocess.run([fixture, root, "300", "fallback"], check=True)
    for key, value in (("PS5_FEX_CONTINUOUS", "0"), ("PS5_FEX_PRIMARY", "0"),
                       ("PS5_FEX_PRIMARY_DEFAULTS", "0"), ("PS5_FEX_AUTO", "0"),
                       ("PS5_FEX_BANKS", "0"), ("PS5_FEX_GPU_PAGES", "0"),
                       ("PS5_FEX_COVERAGE", "1"), ("PS5_FEX_N0", "1"),
                       ("PS5_FEX_TRAIN_EDGES", "1"), ("PS5_FEX_EXPERIMENT_INVERT", "1"),
                       ("PS5_EXPERIMENT_ARM_COLD", "0")):
        run(root, reject=f"arm_runtime_configuration option={key} expected={1-int(value)}",
            **{key: value})
    run(root, PS5_EXPERIMENT_ARM_STATIC="1", reject="arm_static_owner_unavailable")
    run(root, PS5_EXPERIMENT_ARM_STATIC="1", PS5_EXPERIMENT_ARM_COLD="1",
        reject="arm_static_configuration")
    plan = Path(tmp) / "unused.plan"
    run(root, PS5_EXPERIMENT_ARM_STATIC="1", PS5_FEX_CHECKED_PLAN=str(plan),
        reject="arm_static_configuration")
    assert not plan.exists()

    # The guest reaches LAHF after a checked CMP. The final service receives
    # AH through MOVZX, exposing any lost flags across the Unicorn fallback.
    baseline = run(root)
    assert baseline[0]["reason"] == "unresolved_call" and baseline[0]["service_count"] == 303
    assert baseline[1]["event"] == 304 and baseline[1]["current"]["args"][1] == 0x46
    probe = Path(live).with_name("ps5run")
    inspection = json.loads(subprocess.check_output([probe, "inspect", root, "--json"], env=env))
    pin = {"PS5_SELECTED_EXECUTABLE_SHA256": inspection["executable_sha256"]}
    assert run(root, "--native-arm64", **pin) == baseline
    assert run(root, timing=True) == baseline

    # Cross the milestone and stop partway into the next interval.
    long_guest = Path(tmp) / "long"
    subprocess.run([fixture, long_guest, "1000000", "fallback"], check=True)
    report, _ = run(long_guest, timing=True)
    if report["service_count"] != 1_000_003 or report["reason"] != "unresolved_call":
        raise AssertionError("incorrect stop after service milestone")

    # Both entries run independently. Replacing only the inspected folder's
    # executable must fail before dispatch with both selection options unset.
    (long_guest / "eboot.bin").replace(root / "eboot.bin")
    run(root, replaced=True, **pin)
