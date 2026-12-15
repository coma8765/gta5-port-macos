"""Generated worker argument checks and opt-in display probe."""
import json
import subprocess
import sys


def arguments(executable):
    for flags in [
        ["--generated-unknown"],
        ["--generated-interactive", "--audio", "--audio"],
        ["--generated-interactive", "--execute-launch"],
        ["--generated-probe", "--audio"],
        ["--generated-probe", "--hud", "--hud"],
    ]:
        result = subprocess.run([executable, *flags], stdout=subprocess.PIPE, timeout=5)
        if result.returncode != 2 or result.stdout:
            raise RuntimeError(f"unexpected response for {flags}: {result}")


def probe(executable):
    result = subprocess.run([executable, "--generated-probe"], stdout=subprocess.PIPE, timeout=25)
    report = json.loads(result.stdout)
    print(report)
    if result.returncode == 77 and report["status"] == "skip":
        sys.exit(77)
    assert result.returncode == 0 and report["status"] == "pass"
    assert report["source"] == "generated" and report["executed"] is False
    assert report["reason"] == "probe_complete" and report["presented"] == 120
    assert report["submitted"] >= report["completed"] >= report["presented"]
    outstanding = report["submitted"] - report["presented"] - report["dropped"]
    assert 0 <= outstanding <= 2
    assert report["controller_resume"] is True
    assert report["moved"] and report["action"] and report["released"]
    assert report["audio"] == "off" and report["errors"] == 0


if sys.argv[2:] == ["--arguments"]:
    arguments(sys.argv[1])
else:
    probe(sys.argv[1])
