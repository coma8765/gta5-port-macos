"""Join the main executable's service sites to loader routes and optional trace evidence."""
import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path


def read_csv(path):
    with path.open(newline="", encoding="utf-8-sig") as stream:
        return list(csv.DictReader(stream))


def write_csv(path, rows, fields):
    with path.open("w", newline="", encoding="utf-8") as out:
        writer = csv.DictWriter(out, fields, extrasaction="ignore", lineterminator="\n")
        writer.writeheader()
        for row in rows:
            # Keep NIDs starting with + or - literal in spreadsheet programs.
            writer.writerow({k: "'" + v if isinstance(v, str) and v.startswith(("+", "-", "=", "@"))
                             else v for k, v in row.items()})


def names(directory, library):
    base = library.removesuffix(".native").removesuffix("_native")
    if not base.replace("_", "").isalnum():
        raise ValueError("invalid library name")
    result = {}
    for line in (directory / (base + ".txt")).read_text().splitlines():
        if len(line) >= 13 and line[11] == " ":
            nid, name = line[:11], line[12:].strip()
            if result.setdefault(nid, name) != name:
                raise ValueError("conflicting NID names")
    return result


def action_for(name, interactive, scoped):
    if interactive == "offline":
        return "review offline behavior"
    if interactive != "missing":
        return "bound"
    if name in {"__stack_chk_fail", "_Assert", "_ZSt16_Throw_Cpp_errori",
                "_ZSt14_Throw_C_errori", "_ZSt9terminatev", "exit", "catchReturnFromMain"}:
        return "review error or exit path"
    if scoped in ("missing", "terminal"):
        return "implement"
    return "review scoped handler"


def generate(inventory, edges, stubs, output, trace=None, checkpoint=None):
    imports, references, catalog = {}, defaultdict(list), {}
    for edge in read_csv(edges):
        slot = int(edge["slot"], 0)
        if edge["kind"] == "import":
            if slot in imports:
                raise ValueError("duplicate import")
            imports[slot] = edge
        else:
            references[slot].append(edge)
    if references.keys() - imports.keys():
        raise ValueError("orphan reference")
    measured = Counter()
    if trace:
        with trace.open() as log:
            for line in log:
                if line.startswith("TRACE_MS "):
                    _, symbol, count, *_ = line.split()
                    measured[symbol] += int(count)
        if not measured or measured.keys() - {r["symbol"] for r in imports.values()}:
            raise ValueError("trace does not match import set")
    stop = json.loads(checkpoint.read_text()) if checkpoint else {}
    summary, sites = [], []
    for row in read_csv(inventory):
        slot = int(row["slot"], 0)
        imp = imports.pop(slot)
        if imp["symbol"] != row["symbol"] or row["importer"] != "eboot.bin":
            raise ValueError("inventory and executable disagree")
        library, nid = row["library"], row["nid"]
        if library not in catalog:
            catalog[library] = names(stubs, library)
        counts = Counter(e["kind"] for e in references[slot])
        interactive, scoped = imp["interactive"], imp["scoped"]
        available = interactive != "missing"
        name = catalog[library].get(nid, "unknown")
        item = dict(action=action_for(name, interactive, scoped), function=name, module=row["dependency"],
                    library=library, nid=nid, interactive_bound=int(available), interactive_route=interactive,
                    scoped_bound=int(scoped != "missing"), scoped_route=scoped,
                    call_sites=counts["call_thunk"] + counts["call_slot"], jump_sites=counts["jump_thunk"],
                    slot=hex(slot), sampled_calls=measured.get(row["symbol"], ""), stopped_after_frame="")
        for e in references[slot]:
            if e["kind"] == "thunk":
                continue
            is_call = e["kind"] in ("call_slot", "call_thunk")
            stopped = (is_call and row["symbol"] == stop.get("target")
                       and int(e["next"], 0) == stop.get("return_pc"))
            if stopped:
                item["stopped_after_frame"] = stop["service_checkpoint"]["preceding_submission"]
            sites.append(dict(item, instruction=e["kind"], pc=e["pc"], target=e["target"],
                              return_pc=e["next"] if is_call else "",
                              stopped_after_frame=item["stopped_after_frame"] if stopped else ""))
        summary.append(item)
    if imports or not summary:
        raise ValueError("incomplete inventory")
    if checkpoint and sum(r["stopped_after_frame"] != "" for r in sites) != 1:
        raise ValueError("checkpoint did not match exactly one direct call")
    summary.sort(key=lambda r: (r["interactive_bound"], r["action"] == "review error or exit path",
                                -r["call_sites"], -r["jump_sites"], r["function"]))
    output.mkdir(parents=True, exist_ok=True)
    fields = [k for k in summary[0] if k not in ("slot", "sampled_calls", "stopped_after_frame")]
    write_csv(output / "service-coverage.csv", summary, fields)
    write_csv(output / "services-to-add.csv", [r for r in summary if not r["interactive_bound"]], fields)
    write_csv(output / "implemented-services.csv", [r for r in summary if r["interactive_bound"]], fields)
    write_csv(output / "service-trace.csv", summary, list(summary[0]))
    write_csv(output / "service-sites.csv", sites,
              "function module nid instruction pc target return_pc slot stopped_after_frame".split())
    print(len(summary), "imports,", len(sites), "references,", len(measured), "sampled services")
    print(Counter(r["interactive_route"] for r in summary))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("inventory", "edges", "stubs", "output", "trace", "checkpoint"):
        parser.add_argument("--" + key, type=Path, required=key not in ("trace", "checkpoint"))
    generate(**vars(parser.parse_args()))
