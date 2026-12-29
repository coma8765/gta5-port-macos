"""Compare scoped CPU selection and fallback through real startup and service calls."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture, generated, archives = sys.argv[1:]
fex = "--experimental-fexcore"
control = "--unicorn"
# Generated live builds retain Unicorn only for checkpoint diagnostics.
reference = (control, "--checkpoint-observe-from", "1") if generated == "ON" else (control,)
blocks = "--experimental-native-blocks"
batch = "--experimental-arm64-batching"
env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}
timing_option = "PS5_EXPERIMENT_SCOPED_CPU_TIMING"
env.pop(timing_option, None)
env.pop("PS5_SERVICE_TIMING", None)


def run(root, *flags, backend="unicorn", reject=None, timing=False, **settings):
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
    if flags == reference and '"reason":"backend_unqualified"' in p.stdout:
        print(p.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert p.returncode == 1, (flags, p.stdout, p.stderr[-2000:])
    assert f"CPU_BACKEND {backend}" in lines, (flags, p.stderr[-2000:])
    if backend == "fexcore":
        warm = [line for line in lines if line.startswith("ARM_WARM ")]
        assert len(warm) == int(generated == "ON"), warm
        stats, = [json.loads(line.split(" ", 1)[1]) for line in lines if line.startswith("FEX_STATS ")]
        assert stats["native_instructions"] > 0 and stats["fallback_instructions"] > 0, stats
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
            raise AssertionError("inconsistent scoped timing")
    return json.loads(p.stdout), validation


def static_worker(root, mode, *flags, reject=None, **settings):
    p = subprocess.run([live, root, mode, *flags], text=True, capture_output=True, timeout=180,
                       env={**env, "PS5_EXPERIMENT_ARM_STATIC": "1", **settings})
    assert not any(line.startswith(("ARM_STATIC_OWNER ", "ARM_NATIVE ", "FEX_FRAME "))
                   for line in p.stderr.splitlines()), p.stderr[-2000:]
    if reject or p.returncode == 2:
        # Standalone diagnostic headers are also missing a generated owner.
        reason = reject or "arm_static_owner_unavailable"
        assert p.returncode == 2 and f"reason={reason}" in p.stderr.splitlines(), p.stderr[-2000:]
        assert not p.stdout and "CPU_BACKEND " not in p.stderr
        return
    assert generated == "ON" and p.returncode == 1, (p.stdout, p.stderr[-2000:])
    info = json.loads(p.stdout)
    assert info["reason"] == "arm_program_not_admitted" and not info["executed"], info
    assert not info["service_count"] and not info["workers_started"], info
    assert "matched=0" in p.stderr and "ARM_WARM " in p.stderr, p.stderr[-2000:]


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "guest"
    subprocess.run([fixture, root, "300", "fallback"], check=True)
    for args in [(control, fex), (fex, fex), (blocks, batch)]:
        run(root, *args, reject="multiple_cpu_selectors")
    for selector in (fex, blocks, batch, "--native-arm64"):
        if selector == fex and archives == "ON":
            continue
        run(root, selector, "--checkpoint-load", "missing", reject="checkpoint_requires_unicorn")
        run(root, "--checkpoint-save", root / "unused", "--checkpoint-after-init", selector,
            reject="checkpoint_requires_unicorn")
        run(root, selector, "--checkpoint-observe-from", "1", reject="checkpoint_requires_unicorn")
    if generated == "ON":
        for selector in (control, batch, blocks, "--unset-experimental-arm64-batching",
                         "--experimental-fexcore-aot", "--experimental-rosetta"):
            run(root, selector, reject="arm_runtime_requires_native")
        for key, value in (("PS5_FEX_CONTINUOUS", "0"), ("PS5_FEX_PRIMARY", "0"),
                           ("PS5_FEX_PRIMARY_DEFAULTS", "0"), ("PS5_FEX_AUTO", "0"),
                           ("PS5_FEX_BANKS", "0"), ("PS5_FEX_GPU_PAGES", "0"),
                           ("PS5_FEX_COVERAGE", "1"), ("PS5_FEX_N0", "1"),
                           ("PS5_FEX_TRAIN_EDGES", "1"), ("PS5_FEX_EXPERIMENT_INVERT", "1")):
            for args in ((), (fex,)):
                run(root, *args, reject=f"arm_runtime_configuration option={key} expected={1-int(value)}",
                    **{key: value})
    else:
        run(root, "--native-arm64", reject="arm_runtime_unavailable")
        run(root, "--experimental-fexcore-aot", reject="scoped_fex_aot_unsupported")
        run(root, "--experimental-rosetta", reject="scoped_rosetta_unsupported")
        for key, value in (("PS5_FEX_CONTINUOUS", "0"), ("PS5_FEX_PRIMARY", "0"),
                           ("PS5_FEX_COVERAGE", "1")):
            run(root, fex, reject="scoped_fex_configuration", **{key: value})

    baseline = run(root, *reference)
    assert baseline[0]["reason"] == "unresolved_call" and baseline[0]["service_count"] == 303
    assert baseline[1]["event"] == 304 and baseline[1]["current"]["args"][1] == 0x46
    assert run(root, backend="fexcore") == baseline
    assert run(root, fex, backend="fexcore") == baseline
    if archives == "ON":
        state = Path(tmp) / "checked.ps5state"
        saved = subprocess.run([live, root, "--execute-scoped", fex, "--checkpoint-save", state,
                                "--checkpoint-after-calls", "150"], env=env, capture_output=True,
                               text=True, timeout=90)
        assert saved.returncode == 0 and "CPU_BACKEND fexcore" in saved.stderr, saved.stderr[-1000:]
        assert json.loads(saved.stdout)["reason"] == "checkpoint_saved"
        resumed, event = run(root, fex, "--checkpoint-load", state, backend="fexcore")
        assert resumed == baseline[0] and event["current"] == baseline[1]["current"]
        assert event["event"] == baseline[1]["event"]
    assert run(root, backend="fexcore", PS5_EXPERIMENT_ARM_STATIC="0") == baseline
    static_worker(root, "--auto", "--checkpoint-observe-from", "1", reject="arm_static_owner_unavailable")
    static_worker(root, "--execute-launch", PS5_EXPERIMENT_ARM_COLD="1", reject="arm_static_configuration")
    plan = Path(tmp) / "unused.plan"
    static_worker(root, "--execute-session", PS5_FEX_CHECKED_PLAN=str(plan), reject="arm_static_configuration")
    assert not plan.exists()
    # Change padding in the file-backed RX page, leaving all instructions
    # intact. A worker built for this fixture still has to reject the image.
    wrong = Path(tmp) / "wrong"
    subprocess.run([fixture, wrong, "300", "fallback"], check=True)
    image = wrong / "eboot.bin"
    content = bytearray(image.read_bytes())
    content[0x1fff] ^= 1
    image.write_bytes(content)
    static_worker(wrong, "--execute-session", "--validate-runtime", "--extended-mappings",
                  "--skip-draw-flips", "2")
    if generated != "ON":
        assert run(root, PS5_FEX_AUTO="0") == baseline
        assert run(root, blocks) == baseline
        assert run(root, batch) == baseline

    for flags, backend in ((reference, "unicorn"), ((fex,), "fexcore")):
        if run(root, *flags, backend=backend, timing=True) != baseline:
            raise AssertionError("scoped timing changed terminal state or service history")

    # Cross the milestone and stop partway into the next interval.
    long_guest = Path(tmp) / "long"
    subprocess.run([fixture, long_guest, "1000000", "fallback"], check=True)
    report, _ = run(long_guest, fex, backend="fexcore", timing=True)
    if report["service_count"] != 1_000_003 or report["reason"] != "unresolved_call":
        raise AssertionError("incorrect stop after service milestone")
