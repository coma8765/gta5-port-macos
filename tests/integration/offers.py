"""Differential static check. No implementation or private ABI is assumed."""
import json
from pathlib import Path
import subprocess
import sys

from preflight import check, require, verify_image


def compare(source, private):
    if private:
        verify_image(source)
    baseline = check(source)
    if private:
        verify_image(source)
    offers = set()
    for i in baseline["startup_writes"]:
        b = baseline["bindings"][i]
        if b["reason"] == "unresolved_symbol":
            identity = baseline["required_identities"][b["required"]]
            offers.add(f'{identity["abi"]} {identity["kind"]} {identity["identifier"]}')
    require(len(offers) == (4 if private else 1), "unexpected eager imports")
    try:
        trial = json.loads(subprocess.check_output([sys.argv[2], source], timeout=20,
                           input="\n".join(sorted(offers)).encode()))
    finally:
        if private:
            verify_image(source)
    require(trial["executed"] is False and trial["status"] == "blocked", "execution policy")
    for key in ("modules", "initialization", "startup_writes", "deferred_calls", "required_identities"):
        require(trial[key] == baseline[key], f"offers changed {key}")
    if private:
        # Matching a name, kind and importer ABI supplies no independent
        # module/version requirement. Five writes stay blocked and two shared PLT slots still stop.
        require(not trial["selected_providers"] and trial["reason"] == baseline["reason"],
                "invented private provider")
        eager = {b["symbol"] for b in baseline["bindings"] if b["decision"] == "rejected"}
        require(sum(b["deferred"] and b["symbol"] in eager for b in baseline["bindings"]) == 2,
                "unexpected shared PLT slots")
        for b in baseline["bindings"]:
            if b["symbol"] in eager:
                b["reason"] = "insufficient_import_evidence"
        require(trial["bindings"] == baseline["bindings"], "unexpected private binding change")
        require(trial["blockers"] == [s.replace(":unresolved_symbol:", ":insufficient_import_evidence:")
                                      for s in baseline["blockers"]], "dependency changed")
    else:
        binding, = trial["bindings"]
        selected, = trial["selected_providers"]
        require(trial["blockers"] == ["backend_unqualified"] and binding["selected"] == 0
                and binding["decision"] == "bound" and binding["value"] == 0x50000000
                and selected["source"] == "runtime" and selected["identity"]["identifier"] == "fixture_read",
                "typed generated provider")


compare(Path(sys.argv[3]), len(sys.argv) == 5)
