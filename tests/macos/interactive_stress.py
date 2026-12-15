"""Opt-in desktop regression. Run with the built ps5_ui executable."""
import sys

from interactive import launch

for cycle in range(2):
    report = launch(sys.argv[1], "--generated-stress", timeout=55)
    if (report["reason"] != "stress_complete" or report["restarts"] != 12 or
            report["stale_rejected"] != 12 or report["released_sessions"] != 13 or
            report["controller_resume"] is not True or
            report.get("stale_retired") != 12 or
            report["input_resets"] != 13 or report["closed"] is not True or report["presented"] < 8):
        raise RuntimeError(f"launch {cycle + 1} failed stress checks: {report}")
    if (report["tracked_sessions"] != 13 or report["pending_keyboards"] or
            report["pending_producers"] or report["pending_textures"]):
        raise RuntimeError(f"resources still held at stress completion: {report}")
