"""Join a private FEX code map to same-run Instruments CPU Counters exports."""
import argparse
from bisect import bisect_left
from collections import Counter
import json
import xml.etree.ElementTree as ET


def category(op):
    if op in ("BlockEntry", "PendingBranch", "LinkThunk"):
        return op
    if "Guard" in op or "Budget" in op:
        return "guard-budget"
    if op in ("CheckedAcquire", "CheckedRelease"):
        return "checked-memory"
    if op == "VLoadTwoGPRs" or "Register" in op or "Context" in op or op.endswith(("NZCV", "PF", "AF", "DF")):
        return "state"
    if "Mem" in op or op.startswith(("Load", "Store", "VLoad", "VStore")):
        return "memory"
    if "Jump" in op or "Exit" in op or op in ("Call", "Ret"):
        return "control"
    if op.startswith(("V", "F")):
        return "vector-fp"
    return "other"


def rows(path, schema, pid):
    root = ET.parse(path).getroot()
    if [s.get("name") for s in root.iter("schema")] != [schema]:
        raise ValueError(f"expected one {schema} table")
    refs = {e.get("id"): e for e in root.iter() if "id" in e.attrib}

    def resolve(node):
        if node is not None and "ref" in node.attrib:
            return refs[node.get("ref")]
        return node

    for row in root.iter("row"):
        process = resolve(row.find("process"))
        if process is not None and int(resolve(process.find("pid")).text) == pid:
            yield row, resolve


def samples(path, pid):
    counts = Counter()
    for row, resolve in rows(path, "time-profile", pid):
        stack = resolve(row.find("tagged-backtrace"))
        trace = resolve(stack.find("backtrace")) if stack is not None else None
        leaf = resolve(trace.find("frame")) if trace is not None else None
        addr = leaf.get("addr") if leaf is not None else None
        counts[int(addr, 16) if addr else None] += 1
    if not counts:
        raise ValueError("no time samples for map PID")
    return counts


def counters(path, pid):
    # Coarse buckets overlap precise buckets.
    values = []
    for row, resolve in rows(path, "CounterMetricAggregatedForProcess", pid):
        if resolve(row.find("boolean")).text == "1":
            values.append([int(x) for x in resolve(row.find("uint64-array")).text.split()])
    if not values or len({len(v) for v in values}) != 1:
        raise ValueError("missing or inconsistent precise process metrics")
    return dict(intervals=len(values), mean_by_column=[sum(c) / len(c) for c in zip(*values)])


def attribute(lines, counts):
    # Index only sampled PCs. The cache can recycle addresses within a run.
    pcs = sorted(pc for pc in counts if pc is not None)
    owners = {}
    seen = False
    for line in lines:
        seen = True
        start, end, guest, op = line.rstrip("\n").split("\t")
        lo, hi, entry = (int(x, 16) for x in (start, end, guest))
        if not (0 <= entry < 2**64 and 0 <= lo < hi <= 2**64
                 and lo % 4 == hi % 4 == 0 and op and line.endswith("\n")):
            raise ValueError("invalid or truncated code map")
        for i in range(bisect_left(pcs, lo), bisect_left(pcs, hi)):
            pc = pcs[i]
            owners[pc] = None if pc in owners else (hex(entry), op)
    if not seen:
        raise ValueError("empty code map")
    regions, categories, detail = Counter(), Counter(), Counter()
    ambiguous = unmatched = 0
    for pc, n in counts.items():
        if pc not in owners:
            unmatched += n
        elif owners[pc] is None:
            ambiguous += n
        else:
            region, op = owners[pc]
            group = category(op)
            regions[region] += n
            categories[group] += n
            detail[region, group, op] += n
    return dict(total=sum(counts.values()), unmatched=unmatched, ambiguous=ambiguous,
                regions=dict(regions.most_common()), categories=dict(categories.most_common()),
                hot=[dict(region=r, category=g, ir=o, samples=n)
                     for (r, g, o), n in detail.most_common()])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("map")
    parser.add_argument("profile")
    parser.add_argument("--counters")
    args = parser.parse_args()
    with open(args.map, encoding="ascii") as source:
        header = source.readline()
        if not header.endswith("\n"):
            parser.error("missing or truncated header")
        version, pid = header.split("\t")
        if version != "fex-map-v1":
            parser.error("unsupported map")
        report = attribute(source, samples(args.profile, int(pid)))
    report["pid"] = int(pid)
    if args.counters:
        report["process_metrics"] = counters(args.counters, int(pid))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
