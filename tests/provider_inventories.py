"""Opt-in static regression with private inputs. Print aggregate counts only."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys


def inventory(probe, source, expected, eager_slots, max_deferred):
    result = subprocess.run([probe, "--startup", source], capture_output=True, text=True,
                            env=dict(os.environ, PS5_IMPORT_REPORT="providers"), timeout=60)
    assert result.returncode == 0, "startup inspection failed"
    report = json.loads(result.stdout)
    assert not report["executed"] and report["profile"] == "scoped"
    assert report["eager_slots"] == eager_slots and report["deferred_slots"] <= max_deferred
    for field in ("unresolved", "rejected_slots", "startup_issues", "unqualified_dependencies"):
        assert report[field] == 0, field
    symbols = {}
    for line in result.stderr.splitlines():
        if not line.startswith("IMPORT "):
            continue
        _, index, module, library, nid, kind, state, mod_rev, lib_rev, address = line.split()
        assert state in ("bound", "terminal", "deferred")
        key = module, library, nid, kind, mod_rev, lib_rev
        assert (int(address) == 0) == (state == "deferred")
        record = index, state, address
        assert symbols.setdefault(key, record) == record
    assert len(symbols) == expected
    print(f"{len(symbols)} imports, {eager_slots} eager slots, {report['deferred_slots']} deferred slots")
    return symbols


if __name__ == "__main__":
    probe, first, second = sys.argv[1:]
    animal = inventory(probe, first, 408, 5, 9)
    pathless = inventory(probe, second, 1664, 6629, 80)
    with (Path(__file__).resolve().parents[1] / "docs/testing/animal-well-services.csv").open() as source:
        rows = list(csv.DictReader(source))
    assert len(rows) == 406
    for row in rows:
        key = row["module"], row["library"], row["nid"].lstrip("'"), "2", "257", "1"
        assert key in animal
        if row["scoped_bound"] == "1":
            assert animal[key][1] != "deferred"
    # Check the fixed layout independently. Both layouts must preserve all
    # existing coverage as additional interactive handlers become available.
    result = subprocess.run([probe, "--compare", first], capture_output=True, timeout=60)
    assert result.returncode == 0, "interactive inspection failed"
    launch = json.loads(result.stdout)["launch"]
    assert launch["blockers"] == ["backend_unqualified"]
    slots = {}
    for binding in launch["bindings"]:
        if binding["type"] != 7:
            continue
        diag = launch["diagnostics"][binding["diagnostic"]] if "diagnostic" in binding else binding
        identity = launch["required_identities"][diag["required"]]
        slots[identity["module"], binding["symbol"][:11]] = diag["decision"]
    assert len(slots) == len(rows)
    for row in rows:
        decision = slots[row["module"], row["nid"].lstrip("'")]
        assert decision in ("bound", "deferred")
        if row["interactive_bound"] == "1":
            assert decision == "bound"

    shared = animal.keys() & pathless.keys()
    assert shared and all(animal[key][1] == pathless[key][1] for key in shared)
    functions = [key for key in shared if key[3] == "2"]
    assert functions and all(animal[key][2] == pathless[key][2] for key in functions)
    print(f"{len(shared)} shared decisions, {len(functions)} matching function slots")
