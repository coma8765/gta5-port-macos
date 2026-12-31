"""Compare signed Automatic workers with and without observable slice tracing."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def run(worker, image, env, traced=False):
    if traced:
        env = dict(env, PS5_TRACE_SCOPED_SLICES="1")
    p = subprocess.run([worker, image, "--auto", "--skip-draw-flips", "2", "--scoped-seconds", "20"],
                       env=env, capture_output=True, text=True, timeout=120)
    assert p.returncode == 1 and "ARM_STATIC_OWNER admitted=1" in p.stderr, p.stderr[-1000:]
    info = json.loads(p.stdout)
    assert info["reason"] == "unresolved_call" and info["nid"] == "BBBBBBBBBBB", info
    lines = p.stderr.splitlines()

    def row(prefix):
        line, = (s.removeprefix(prefix) for s in lines if s.startswith(prefix))
        return line

    cpu = json.loads(row("FEX_STATS "))
    timing = json.loads(row("SCOPED_CPU "))
    traps = int(re.search(r"services=(\d+)", row("FEX_REGIONS "))[1])
    charges = int(re.search(r"native_charges=(\d+)", row("ARM_CHECKED_SUMMARY "))[1])
    assert cpu["native_instructions"] == charges, cpu
    stats = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", row("SCOPED_SCALAR "))}
    assert stats["ticks"] == timing["dispatches"] + stats["direct"] == traps, (stats, timing, traps)
    assert cpu["dispatches"] == timing["dispatches"] and not cpu["budget_exits"], cpu
    return (info, traps, cpu["native_instructions"], cpu["fallback_instructions"]), stats


def check(build, fixture, root):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    env.update(PS5_EXPERIMENT_ARM_STATIC="1", PS5_EXPERIMENT_SCOPED_CPU_TIMING="1", PS5_FEX_TIMING="1")
    script = Path(__file__).resolve().parents[2] / "tools/arm_prebuild.py"
    count = 8192  # span two complete caller windows
    for mode in ("scalar-ready", "scalar-mixed", "scalar-refused"):
        image = root / mode
        subprocess.run([fixture, image, str(count), mode], check=True)
        worker = subprocess.check_output([sys.executable, "-B", script, "--build-dir", build,
                                          "--source", image], env=env, text=True).strip()
        expected, ordinary = run(worker, image, env, traced=True)
        actual, stats = run(worker, image, env)
        assert expected == actual and ordinary["direct"] == 0, (expected, actual, ordinary)
        info, traps, *_ = actual
        assert info["service_count"] == count + 3 and traps == count + 4, actual
        assert info["window_end"] == count and info["busiest_count"] == 4096, info
        if mode == "scalar-ready":
            # The unresolved terminal marker has a different call site.
            assert stats["site"] == 1, stats
            assert stats["direct"] >= count - 3 and not stats["nonfinite"], stats
        elif mode == "scalar-mixed":
            assert count // 2 - 3 <= stats["direct"] <= count // 2 and stats["nonfinite"] == count // 2, stats
        else:
            assert stats["direct"] == 0 and stats["nonfinite"] == count, stats


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        check(sys.argv[1], sys.argv[2], Path(folder))
