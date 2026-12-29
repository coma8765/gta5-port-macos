"""Real launcher, generated guest, 130 worker lifetimes and checkpoint replay."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture, *extra = sys.argv[1:]
env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_FEX_", "PS5_EXPERIMENT_ARM_"))}


def run(*args, save=False):
    p = subprocess.run([live, guest, "--execute-scoped", "--validate-runtime", *args],
                       capture_output=True, text=True, timeout=180, env=env)
    if '"reason":"backend_unqualified"' in p.stdout:
        print(p.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert p.returncode == (0 if save else 1), (args, p.stdout, p.stderr[-1000:])
    info = json.loads(p.stdout)
    if save:
        assert info["reason"] == "checkpoint_saved" and info["workers_started"] == 80, info
        return
    assert info["reason"] == "unresolved_call" and info["nid"] == "BBBBBBBBBBB", info
    assert info["workers_started"] == info["workers_exited"] == 130 and not info["worker_create_errors"], info
    assert info["service_count"] == 263, info
    report, = [json.loads(x) for x in p.stderr.splitlines() if x.startswith('{"type":"runtime_validation"')]
    parent, *children = report["worker_lifecycle"]
    restored = "--checkpoint-load" in args
    assert parent["origin"] == ("restored" if restored else "main")
    assert parent["parks"] == parent["saved_resumes"] == (51 if restored else 130), parent
    assert parent["state"] == "runnable" and parent["last_service_event"] == report["event"]
    assert report["worker_retirements_dropped"] == (0 if restored else 66)
    assert [c["generation"] for c in children] == list(range(2, 53) if restored else range(68, 132))
    for i, child in enumerate(children):
        assert child["state"] == "retired" and child["dispatches"] > 0, child
        assert child["first_dispatch_event"] == child["retired_event"] > child["created_event"]
        assert not child["fresh_services"] and not child["saved_resumes"]
        if restored and i == 0:
            assert child["origin"] == "restored" and not child["created_event"]
        else:
            assert child["origin"] == "created" and child["created_event"]
    if "--experimental-fexcore" in args:
        stats, = [json.loads(x.split(" ", 1)[1]) for x in p.stderr.splitlines() if x.startswith("FEX_STATS ")]
        assert stats["native_instructions"] > 0, stats
    return info, report["current"]


with tempfile.TemporaryDirectory() as tmp:
    guest = Path(tmp) / "guest"
    state = Path(tmp) / "worker.ps5state"
    subprocess.run([fixture, guest, "130", "recycle"], check=True)
    baseline = run("--unicorn")
    # Three initial calls, 79 create/join pairs and the creation of worker 80.
    run("--unicorn", "--checkpoint-save", state, "--checkpoint-after-calls", "162", save=True)
    assert run("--unicorn", "--checkpoint-load", state) == baseline, "resume changed worker identity or progress"
    if "fex" in extra:
        assert run("--experimental-fexcore") == baseline, "FEX changed worker identity or progress"

    spin = Path(tmp) / "spin"
    subprocess.run([fixture, spin, "1", "recycle"], check=True)
    def control(*args):
        p = subprocess.run([live, spin, "--execute-scoped", "--unicorn", *args],
                           capture_output=True, text=True, timeout=60, env=env)
        assert p.returncode == 1, p.stderr[-1000:]
        return json.loads(p.stdout), [json.loads(x) for x in p.stderr.splitlines()
                                      if x.startswith('{"type":"runtime_validation"')]

    plain, disabled = control()
    checked, (report,) = control("--validate-runtime")
    assert plain == checked and not disabled and checked["workers_exited"] == 1
    parent, child = report["worker_lifecycle"]
    assert child["dispatches"] == child["budget_exits"] + 1 > 1 and not child["fresh_services"]
    assert child["first_tick"] < child["last_tick"]
    assert child["last_budget_event"] == child["retired_event"]
    assert parent["last_park_event"] < child["first_dispatch_event"] < parent["last_resume_event"]
    assert parent["parks"] == parent["saved_resumes"] == 1
