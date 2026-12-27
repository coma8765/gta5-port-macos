"""Exercise GPU rejection diagnostics against generated chained submissions."""
import os
import re
import subprocess
import sys


def run(setting):
    env = os.environ.copy()
    env.pop("PS5_TRACE_GPU_FAILURE", None)
    if setting is not None:
        env["PS5_TRACE_GPU_FAILURE"] = setting
    result = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=30)
    if result.returncode == 77:
        sys.exit(77)
    assert result.returncode == 0, result.stderr
    return result


baseline = run(None)
assert "GPU_FAILURE" not in baseline.stderr
assert run("10").stderr == baseline.stderr
traced = run("1")
assert traced.stdout == baseline.stdout
assert "deadbeef" not in traced.stderr.lower() and "3735928559" not in traced.stderr
lines = [line for line in traced.stderr.splitlines() if line.startswith("GPU_FAILURE ")]


def expect(sequence, phase, segment, site, offset, total, header):
    matches = [line for line in lines if line.startswith(f"GPU_FAILURE sequence={sequence} ")]
    assert len(matches) == 1, matches
    line, = matches
    assert len(line) < 16384
    assert re.search(rf" phase={phase} segment={segment} index=0 site=scoped_chain_{site}\.hpp:[1-9]\d*"
                     rf" offset={offset} total={total} ", line), line
    preview, packets = line.split(" words=")[1].split(" packets=")
    assert f" {offset}:{header}" in preview and packets.startswith(f" {offset}:{header}/"), line


expect(41, "initial", "parent", "sync", 6, 20, "c0004200")
expect(42, "initial", "terminal", "sync", 54, 184, "c002fe00")
expect(43, "initial", "terminal", "draw", 58, 184, "c0027600")
expect(3, "resumed", "terminal", "sync", 6, 14, "c0064900")
