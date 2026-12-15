"""Exercise desktop report rejection without launching AppKit or a GPU."""
from subprocess import CompletedProcess
from unittest.mock import patch
import json

from interactive import probe


def check(valid, **updates):
    fields = dict(source="generated", executed=False, status="pass", reason="probe_complete",
                  submitted=123, completed=122, presented=120, dropped=2, restarts=0, errors=0,
                  median_ms=16, p95_ms=20, p99_ms=24, fps=60, hud=False, audio="off",
                  moved=True, action=True, released=True, controller_resume=True)
    fields.update(updates)
    result = CompletedProcess([], 0, json.dumps(fields).encode(), b"")
    with patch("interactive.subprocess.run", return_value=result):
        try:
            probe("fixture", "--generated-probe")
        except RuntimeError:
            if valid:
                raise
        else:
            if not valid:
                raise RuntimeError(f"accepted inconsistent report {updates}")


check(True)
check(True, submitted=124)
check(False, completed=120)
check(False, submitted=125)
check(False, completed=124)
check(False, dropped=-1)
check(False, dropped=1.5)
check(False, dropped=True)
check(False, controller_resume=False)
