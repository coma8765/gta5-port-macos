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

# Independent fixture expectations, including both references to the same
# object. Pair each eager function with its own JUMP_SLOT by target address.
expected = {
    0x2a18048: (1, "P330P3dFF68#D#E", "libc.prx", "data", 0x61000000),
    0x2a64018: (1, "P330P3dFF68#D#E", "libc.prx", "data", 0x61000000),
    0x2a52618: (6, "f7uOxY9mM1U#C#D", "libkernel.prx", "data", 0x61001000),
    0x2a52620: (6, "gQX+4GDQjpM#D#E", "libc.prx", "function", 0x70000001),
    0x2a52690: (7, "gQX+4GDQjpM#D#E", "libc.prx", "function", 0x70000001),
    0x2a52628: (6, "tIhsqj0qsFE#D#E", "libc.prx", "function", 0x70000002),
    0x2a52698: (7, "tIhsqj0qsFE#D#E", "libc.prx", "function", 0x70000002),
}
for binding in trial["bindings"]:
    if binding["target"] not in expected:
        require(binding["type"] not in (1, 6), "unexpected eager target")
        continue
    require(binding["decision"] == "bound", "missing eager or PLT provider")
    provider = trial["selected_providers"][binding["selected"]]
    identity = provider["identity"]
    require((binding["type"], binding["symbol"], identity["module"], identity["kind"],
             provider["address"]) == expected.pop(binding["target"]), "wrong eager backing")
require(not expected, "missing eager or PLT target")
