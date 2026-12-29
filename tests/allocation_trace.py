"""Replay redacted service events and partial or legacy logs without a game."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

probe = sys.argv[1]


def analyze(data, status="complete", path=None):
    result = subprocess.run([probe, "--allocation-trace", path or "-"], input=data, capture_output=True,
                            timeout=10, text=True)
    assert result.returncode == int(status not in ("complete", "failures_only")), result
    assert not result.stderr and "private" not in result.stdout and "1234abcd" not in result.stdout
    doc = json.loads(result.stdout)
    assert doc["status"] == status and doc["executed"] is False, doc
    return doc


if len(sys.argv) == 3:
    for setting in ("0", "10", "1"):
        env = dict(os.environ, PS5_TRACE_ALLOCATIONS=setting)
        env.pop("PS5_TRACE_SCOPED_MAP", None)
        proc = subprocess.run([sys.argv[2], "--allocation-trace"], text=True, timeout=30,
                              capture_output=True, env=env)
        if proc.returncode == 77:
            sys.exit(77)
        assert proc.returncode == 0, proc
        if setting != "1":
            assert "PS5_ALLOC" not in proc.stderr
            continue
        assert "9000000000" not in proc.stderr and "SCOPED_MAP_FAILURE" not in proc.stderr
        doc = analyze(proc.stderr)
        assert doc["allocations"] == 2 and doc["frees"] == 1 and doc["maps"] == 2, doc
        assert doc["findings"] == {"double_free": 1, "map_physical_overlap": 1, "direct_exhausted": 1}
        assert doc["first_direct_failure"] == dict(requested_bytes=262144, largest_eligible_bytes=131072)
    sys.exit(0)


def trace(*events):
    rows = ("begin 1 16777216", *events, "end 0 0")
    return "".join(f"PS5_ALLOC {i} {row}\n" for i, row in enumerate(rows))


# Adjacent and reused addresses are legal. A failed release never removes a live block.
data = trace("alloc 0 32", "alloc 32 16", "free 0 0", "alloc 0 32", "invalid_free 32 0",
             "free 32 0", "free 32 0", "alloc 16 32", "invalid_realloc 0 0",
             "fragmented 1024 512", "exhausted 4096 0", "map_virtual_overlap 0 0",
             "map 16384 0", "unmap 16384 0")
report = analyze("private preamble\n" + data)
assert report["maps"] == report["unmaps"] == 1 and report["first_finding_event"] == 5
assert report["peak_heap_bytes"] == 48 and report["retained_heap_bytes"] == 32
assert report["findings"] == dict(invalid_free=1, double_free=1, heap_overlap=1, invalid_realloc=1,
                                  fragmented=1, exhausted=1, map_virtual_overlap=1), report
assert not analyze(trace("alloc 0 16", "free 0 0", "alloc 0 16"))["findings"]
assert analyze(trace("alloc 0 16", "retire 0 0", "alloc 0 16"))["findings"] == {"heap_overlap": 1}
assert analyze(trace("direct_exhausted 65536 32768", "direct_exhausted 131072 16384"))[
    "first_direct_failure"] == dict(requested_bytes=65536, largest_eligible_bytes=32768)
analyze("private log only\n", "no_trace")
analyze("PS5_ALLOC 0 begin 1 16777216\n", "incomplete")
analyze(trace().replace("end", "truncated"), "truncated")
for invalid in (trace("alloc 0 0"), trace("alloc 16777200 32"), trace("alloc 18446744073709551615 16"),
                trace("unknown 0 0"), trace() + trace(), trace().replace("1 end", "2 end")):
    analyze(invalid, "invalid_trace")
with tempfile.TemporaryDirectory() as root:
    path = Path(root) / "private.log"
    analyze(None, "unreadable", path)
    path.write_text("SCOPED_MAP_FAILURE reason=physical_overlap result=8002000c address=1234abcd\n"
                    "SCOPED_MAP_CONFLICT address=1234abcd\nSCOPED_MAP_CONFLICT address=1234abcd\n"
                    "SCOPED_DIRECT_FAILURE reason=ledger result=8002000c live=1 limit=1\n")
    assert analyze(None, "failures_only", path)["findings"] == dict(map_physical_overlap=1, direct_ledger=1)
    path.write_text(data)
    assert analyze(None, path=path) == report
