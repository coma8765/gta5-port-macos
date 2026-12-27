"""Check the build and runtime gates for a rejected two-view overlap."""
import os
import subprocess
import sys


_, executable, requested, config = sys.argv
enabled = requested == "1" and config.lower() != "--config=release"
for setting in (None, "0", "10", "1"):
    env = os.environ.copy()
    env.pop("PS5_TRACE_SCOPED_MAP", None)
    if setting is not None:
        env["PS5_TRACE_SCOPED_MAP"] = setting
    result = subprocess.run([executable, "--physical-overlap"], env=env,
                            capture_output=True, text=True, timeout=30)
    if result.returncode == 77:
        sys.exit(77)
    assert result.returncode == 0, result.stderr
    lines = [line for line in result.stderr.splitlines() if line.startswith("SCOPED_MAP_")]
    if not enabled or setting != "1":
        assert not lines, (setting, lines)
        continue
    assert len(lines) == 3, lines
    assert lines[0].startswith("SCOPED_MAP_FAILURE reason=physical_overlap result=8002000c "), lines
    assert lines[1:] == [
        "SCOPED_MAP_CONFLICT address=9000000000 physical=100000000 size=65536 "
        "intersection_start=100008000 intersection_size=32768",
        "SCOPED_MAP_CONFLICT address=9000010000 physical=100010000 size=65536 "
        "intersection_start=100010000 intersection_size=32768",
    ], lines
