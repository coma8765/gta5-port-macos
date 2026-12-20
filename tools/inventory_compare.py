"""Compare bare and real-time headless-audio static link decisions.

    python3 -B tools/inventory_compare.py --probe build/ps5_inventory_probe SOURCE

bare uses no runtime registry. launch uses the exact realtime profile.
catalog selects only the modules requested by the guest from that profile.
SOURCE must remain unchanged across all reads. Exit 0 means all static
reports completed, even when blocked. Exit 1 means inspection failed.
Counts cover relocation decisions across mapped modules. Null means unknown.
entry_relocations counts raw ELF relocation types in the entry module only,
separately for DT_RELA and DT_JMPREL (plt). The scan allows 1,048,576 records
combined and 256 types per table. It does not qualify targets or symbols for
binding. A reason replaces unavailable counts. Mapping limits still apply.
Deferred calls must stop before use. No execution or display is tested.
"""
import argparse
import json
import subprocess

DECISIONS = ("bound", "deferred", "relative", "weak_zero", "rejected")


def summarize(report):
    if report["track"] != "check" or report["executed"] is not False:
        raise ValueError("expected static preflight")
    result = {key: report[key] for key in ("status", "last_stage", "reason")}
    result.update(blockers=report.get("blockers"), counts=None)
    if report["status"] == "fail":
        return result
    if report["status"] != "blocked" or "backend_unqualified" not in report["blockers"]:
        raise ValueError("unexpected backend qualification")
    modules = report["modules"]
    expected = sum(sum(m["relocation_counts"].values()) for m in modules)
    if not modules or expected != len(report["bindings"]):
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
