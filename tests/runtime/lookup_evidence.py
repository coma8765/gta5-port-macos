"""Correlate two generated guest paths with the same optional lookup failures."""

import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

TOOLS = Path(__file__).resolve().parents[2] / "tools"
PLUGINS = "Media/Plugins/"


def check(build, fixture, root, required):
    app = root / ("required" if required else "optional")
    subprocess.run([fixture, app, "1", "lookup-" + app.name], check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    python = [sys.executable, "-B"]
    prepare = subprocess.run([*python, TOOLS / "arm_prebuild.py", "--build-dir", build, "--source", app],
                             capture_output=True, text=True, env=env, check=True)
    worker = Path(prepare.stdout.strip())
    flags = [worker, app, "--execute-session", "--native-arm64", "--validate-runtime", "--scoped-seconds", "20"]
    if not required:
        quiet = subprocess.run(flags, env=env, capture_output=True, timeout=60)
        assert b"PLUGIN_LOOKUP " not in quiet.stderr
    log = root / "guest.log"
    with log.open("wb") as stream:
        run = subprocess.run(flags, env=dict(env, PS5_IMPORT_REPORT="lookups"), stdout=subprocess.PIPE,
                             stderr=stream, timeout=60)
    result = json.loads(run.stdout)
    assert run.returncode == 1 and result["executed"] and not result["worker_create_errors"]
    assert result["reason"] == ("guest_libc_abort" if required else "unresolved_call")
    lines = log.read_text().splitlines()
    assert any(line.startswith("ARM_STATIC_OWNER admitted=1") for line in lines)
    current, = [json.loads(line)["current"] for line in lines if line.startswith('{"type":"runtime_validation"')]
    if required:
        assert current["nid"] == "L1SBTkC+Cvw"
    else:
        assert current["nid"] == "BBBBBBBBBBB" and current["args"][:2] == [121233, 38]
        assert json.loads(quiet.stdout)["service_count"] == result["service_count"] == 13

    out = root / (app.name + "-report")
    policy = root / "rules.json"
    policy.write_text(json.dumps([
        dict(importer="eboot.bin", module=PLUGINS+"missing.prx", required=False, fallback=[PLUGINS+"guest.prx"]),
        dict(importer="eboot.bin", module=PLUGINS+"guest.prx", symbol="optionalHook", required=False),
        dict(importer="eboot.bin", module=PLUGINS+"required.prx", required=True),
    ]))
    audit = subprocess.run([*python, TOOLS / "analyze_imports.py", app, "--build", build, "--out", out,
                            "--lookup-events", log, "--lookup-policy", policy], capture_output=True, text=True)
    assert audit.returncode == int(required), audit.stderr
    report = json.loads((out / "report.json").read_bytes())
    assert not report["executed"] and not report["blockers"] and not report["scan_warnings"]
    evidence = report["lookup_evidence"]
    assert not evidence["truncated"] and evidence["required_failures"] == ([9] if required else [])
    events = evidence["events"]
    assert len(events) == 8 + required and all(e["importer"] == "eboot.bin" and e["offset"] for e in events)
    assert events[0]["recovered_by"] == 2 and events[1]["fallback_for"] == 1
    assert events[2]["requirement"] == "optional" and not events[2]["provider"]
    assert [(e["provider"], e["handle"]) for e in events if e["symbol"] == "guestValue"] == [
        (PLUGINS+"guest.prx", 1), (PLUGINS+"other.prx", 2)]
    with (out / "lookup_observations.csv").open() as stream:
        observed = {(r["library"].split("/")[-1], r["function"]): r["observation"] for r in csv.DictReader(stream)}
    assert observed["missing.prx", "guestValue"] == "load_fallback"
    assert observed["guest.prx", "optionalHook"] == "failed"
    assert observed["guest.prx", "guestValue"] == observed["other.prx", "guestValue"] == "resolved"
    assert observed["kernel32.dll", "GetTickCount"] == "unobserved"
    if required:
        assert observed["required.prx", "guestValue"] == "load_failed"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        for fatal in (False, True):
            check(Path(sys.argv[1]), sys.argv[2], Path(folder), fatal)
