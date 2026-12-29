"""Compare bare and real-time headless-audio static link decisions.

    python3 -B tools/inventory_compare.py --probe build/ps5_inventory_probe SOURCE

bare uses no runtime registry. launch uses the exact realtime profile.
catalog selects only the modules requested by the guest from that profile.
SOURCE must remain unchanged across all reads. Exit 0 means all static
reports completed, even when blocked. Exit 1 means inspection failed.
The counts field covers individual decisions across mapped modules. Null means
unknown. compact_relative_count is a separate total of ordinary RELATIVE
records stored without individual decisions. It does not certify writes.
entry_relocations counts raw ELF relocation types in the entry module only,
separately for DT_RELA and DT_JMPREL (plt). The scan allows 2,097,152 records
combined and 256 types per table. It does not qualify targets or symbols for
binding. A reason replaces unavailable counts. Mapping limits still apply.
Deferred calls must stop before use. No execution or display is tested.
"""
import argparse
from collections import Counter
import json
import subprocess

DECISIONS = ("bound", "deferred", "relative", "weak_zero", "rejected", "tls_module")


def summarize(report):
    if report["track"] != "check" or report["executed"] is not False:
        raise ValueError("expected static preflight")
    result = {key: report[key] for key in ("status", "last_stage", "reason")}
    result.update(blockers=report.get("blockers"), counts=None, compact_relative_count=None)
    if report["status"] == "fail":
        return result
    if report["status"] != "blocked" or "backend_unqualified" not in report["blockers"]:
        raise ValueError("unexpected backend qualification")
    modules = report["modules"]
    if not modules:
        return result
    compact = 0
    expected = Counter()
    for module in modules:
        types = module["relocation_counts"]
        if "compact_relative_count" in module:
            n = module["compact_relative_count"]
            if type(n) is not int or n < 0 or n != types.get("8", 0):
                return result
            compact += n
        for kind, count in types.items():
            if kind != "8" or "compact_relative_count" not in module:
                expected[module["name"], int(kind)] += count
    result["compact_relative_count"] = compact
    actual = Counter((b["module"], b["type"]) for b in report["bindings"])
    if expected != actual:
        return result
    counts = dict.fromkeys(DECISIONS, 0)
    for binding in report["bindings"]:
        diag = report["diagnostics"][binding["diagnostic"]] if "diagnostic" in binding else binding
        counts[diag["decision"]] += 1
    result["counts"] = counts
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--probe", required=True)
    parser.add_argument("source")
    args = parser.parse_args()
    run = subprocess.run([args.probe, "--compare", args.source], stdout=subprocess.PIPE)
    reports = json.loads(run.stdout)
    result = {name: summarize(reports[name]) for name in ("bare", "launch", "catalog")}
    result["native_imports"] = reports["native_imports"]
    tables = reports["entry_relocations"]
    if "reason" not in tables:
        tables["total"] = sum(sum(types.values()) for types in tables.values())
    result["entry_relocations"] = tables
    result.update(schema_version=1, executed=False, launch_profile="execute-launch realtime headless-audio",
                  gpu_completion="unknown", presentation="unknown", interaction="unknown")
    print(json.dumps(result, indent=2))
    return run.returncode


if __name__ == "__main__":
    raise SystemExit(main())
