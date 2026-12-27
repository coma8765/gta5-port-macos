"""Opt-in cold launches. Keep paths, diagnostics and guest data local."""
import json
import subprocess
import sys

live, *sources = sys.argv[1:]
if len(sources) != 2:
    sys.exit("Expected ps5_live and two application sources")

for index, source in enumerate(sources, 1):
    result = subprocess.run([live, source, "--execute-session", "--stop-after-first-submission",
                             "--validate-runtime", "--extended-mappings", "--scoped-seconds", "1800"],
                            capture_output=True, text=True, timeout=1920)
    report = json.loads(result.stdout)
    assert result.returncode == 0 and report["reason"] == "submission_ready", (index, report["reason"])
    assert report["executed"] and report["service_count"] > 0
    assert report["graphics_submission"] in ("graphics", "compute") and report["command_words"] > 0
    assert report["retired_submissions"] == report["frames"] == 0
    assert report["capture_file"] == "none"
    print(f"Guest {index} reached {report['graphics_submission']} submission")
    # Sequence zero belongs to the diagnostic stop. Qualification controls
    # may emit their own counters before the live engine is constructed.
    records = result.stderr.rsplit("CPU_BACKEND ", 1)[-1].splitlines()
    for line in records:
        if line.startswith("ARM_NATIVE 0 "):
            fields = line.split()
            print(f"Generated ARM64 charges {fields[4]}, checked FEX retired {fields[8]}")
