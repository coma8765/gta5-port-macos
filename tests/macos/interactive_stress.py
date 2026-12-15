"""Opt-in desktop regression. Run with the built ps5_ui executable."""
import json
import subprocess
import sys

for launch in range(2):
    result = subprocess.run([sys.argv[1], "--generated-stress"], stdout=subprocess.PIPE,
                            timeout=55, check=False)
    if not result.stdout:
        raise RuntimeError(f"launch {launch + 1}: no stress report (exit {result.returncode})")
    report = json.loads(result.stdout)
    print(report, flush=True)
    if result.returncode == 77 and report["status"] == "skip":
        sys.exit(77)
    assert result.returncode == 0 and report["status"] == "pass"
    assert report["source"] == "generated" and report["executed"] is False
    assert report["reason"] == "stress_complete" and report["restarts"] == 12
    assert report["stale_rejected"] == 12 and report["released_sessions"] == 13
    assert report["controller_resume"] is True
    assert report["input_resets"] == 13 and report["closed"] is True
    assert report["submitted"] >= report["completed"] >= report["presented"] >= 8
    assert report["audio"] == "off" and report["errors"] == 0
    if (report["tracked_sessions"] != 13 or report["pending_keyboards"] or
            report["pending_producers"] or report["pending_textures"]):
        raise RuntimeError(f"resources still held at stress completion: {report}")
