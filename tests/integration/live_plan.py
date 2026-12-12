"""Only the explicit profile may replace the 17 absent or rejected libraries."""
from collections import Counter
import json
from pathlib import Path
import subprocess
import sys

from preflight import check, require, verify_image

source = Path(sys.argv[3])
verify_image(source)
baseline = check(source)
verify_image(source)
try:
    trial = json.loads(subprocess.check_output([sys.argv[2], source], timeout=15))
finally:
    verify_image(source)
require(trial["executed"] is False and trial["blockers"] == ["backend_unqualified"],
        "static check changed execution policy")
requirements = trial["modules"][0]["dependency_requirements"]
require(len(requirements) == 17 and all(
    d["runtime_provider"] == "stateless" and d["tls"] is False and
    d["initializers"] is None and d["selected_module"] is None for d in requirements),
    "guest provider selected")
require(len(baseline["bindings"]) == len(trial["bindings"]) == 3223, "lost relocations")
changes = Counter()
for old, new in zip(baseline["bindings"], trial["bindings"]):
    for key in ("module", "symbol", "type", "target", "addend"):
        require(old[key] == new[key], "relocation identity changed")
    if new["decision"] == "bound":
        changes[old["decision"], new["type"]] += 1
        provider = trial["selected_providers"][new["selected"]]
        require(provider["source"] == "runtime" and new["value"] == provider["address"] and
                provider["identity"]["identifier"] == old["symbol"], "wrong provider")
    else:
        require(old["decision"] == new["decision"] and old["value"] == new["value"] and
                old["deferred"] == new["deferred"], "unexpected relocation change")
require(changes == {("rejected", 1): 2, ("rejected", 6): 3, ("deferred", 7): 3},
        "unexpected profile changes")
