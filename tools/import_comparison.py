"""Compare completed scoped inventories without copying private report text."""

import json
from collections import defaultdict

from import_lookups import validate_event

FIELDS = "importer dependency module library nid kind abi module_version library_version symbol_index timing status reason provider".split()
IDENTITY = FIELDS[1:9]
DEPS = "importer dependency resolution selected_image candidate_on_disk candidate_note".split()
GAPS = {"deferred", "rejected", "unresolved"}


def read_report(path):
    try:
        path = path.expanduser()
        return json.loads((path / "report.json" if path.is_dir() else path).read_bytes())
    except (OSError, ValueError, RecursionError):
        raise ValueError("Cannot read comparison report JSON") from None


def require(condition):
    if not condition:
        raise ValueError("Invalid or incomplete scoped comparison report")


def lookup_states(report):
    if "lookup_evidence" not in report:
        return {}
    evidence = report["lookup_evidence"]
    events = evidence["events"]
    failed = evidence["required_failures"]
    require(isinstance(events, list) and len(events) <= 4096 and isinstance(failed, list)
            and type(evidence["truncated"]) is bool
            and all(type(i) is int and 1 <= i <= len(events) for i in failed))
    failed = set(failed)
    states = defaultdict(dict)
    for i, event in enumerate(events, 1):
        raw = {k: v for k, v in event.items() if k not in ("requirement", "fallback_for", "recovered_by")}
        validate_event(raw, i)
        require(event["requirement"] in ("required", "optional", "unknown"))
        ok = event["outcome"] == "ok"
        required = event["requirement"] == "required"
        recovered = event["recovered_by"]
        require(type(recovered) is int and (not recovered or i < recovered <= len(events)))
        if recovered:
            alt = events[recovered - 1]
            require(not ok and alt["outcome"] == "ok" and alt["event"] > event["event"]
                    and alt["thread"] == event["thread"] and alt["op"] == event["op"]
                    and alt["symbol"] == event["symbol"]
                    and alt["importer"].removeprefix("/app0/") == event["importer"].removeprefix("/app0/"))
        if i in failed:
            require(required and not ok and not recovered)
        if not required:
            continue
        require(event["op"] in ("load", "resolve") and bool(event["symbol"]) == (event["op"] == "resolve"))
        key = (event["importer"].removeprefix("/app0/"), event["op"],
               event["module"].removeprefix("/app0/"), event["symbol"])
        # Policy classifies requests, not sequence numbers or transient handles.
        state = "ok" if ok else "fallback" if recovered else "failed" if i in failed else "unknown"
        require(state != "unknown" or evidence["truncated"])
        states[key][state] = i
    return states


def index(report):
    require(report["profile"] == "scoped" and report["executed"] is False
            and report["startup_probe"]["profile"] == "scoped" and report["startup_probe"]["executed"] is False
            and all(isinstance(report.get(k, ""), str) for k in ("application", "title_id"))
            and report["inventory_complete"] is True and report["checked_against_project_probe"] is True
            and report.get("additional_complete", True) is True and not report.get("scan_warnings")
            and isinstance(report["imports"], list) and isinstance(report["dependencies"], list)
            and report["totals"]["import_slots"] == len(report["imports"])
            and report["totals"]["dependency_edges"] == len(report["dependencies"]))
    edges = {}
    for i, row in enumerate(report["dependencies"], 1):
        key = row["importer"], row["dependency"]
        require(all(key) and key not in edges and all(isinstance(row[k], str) for k in DEPS)
                and row["resolution"] in ("guest", "runtime", "missing", "unqualified", "unverified")
                and bool(row["selected_image"]) == (row["resolution"] == "guest"))
        edges[key] = (row["resolution"], row["selected_image"], i)

    slots = defaultdict(list)
    for i, row in enumerate(report["imports"], 1):
        status, provider = row["status"], row["provider"]
        require(all(isinstance(row[k], str) for k in FIELDS)
                and all(row[k] for k in FIELDS[:11])
                and all(row[k].isdecimal() for k in FIELDS[6:10])
                and row["kind"] in ("function", "data", "unknown") and row["timing"] in ("lazy", "eager")
                and status in GAPS | {"guest", "runtime", "terminal"})
        if status == "guest":
            if not provider or provider != edges[row["importer"], row["dependency"]][1]:
                status = "incompatible_provider"
        elif status in ("runtime", "terminal") and provider != "runtime":
            status = "incompatible_provider"
        slots[tuple(row[k] for k in FIELDS[:11])].append((status, provider, i))

    return edges, slots, lookup_states(report)


def compare(before, after):
    try:
        old_edges, old_slots, old_calls = index(before)
        edges, slots, calls = index(after)
    except (KeyError, IndexError, TypeError, AttributeError):
        raise ValueError("Malformed scoped comparison report") from None

    # Without application metadata, use the exact entry request set as
    # a conservative compatibility check. Guest image selection may vary.
    old = {k for k in old_slots if k[0] == "eboot.bin"}
    new = {k for k in slots if k[0] == "eboot.bin"}
    common_labels = [k for k in ("title_id", "application") if before.get(k) and after.get(k)]
    if (not old.intersection(new) or (not common_labels and old != new)
            or any(before[k] != after[k] for k in common_labels)):
        raise ValueError("Unrelated or incompatible application inventories")

    result = dict(regressions=[], changes=[], unavailable=[], unchanged_gaps=0)

    def record(group, table, reason, previous, current):
        result[group].append(dict(table=table, reason=reason, before=previous, after=current))

    for key, (status, image, i) in old_edges.items():
        if status not in ("guest", "runtime"):
            continue
        if key not in edges:
            record("unavailable", "dependencies", "edge_not_observed", i, None)
            continue
        current, selected, j = edges[key]
        if current not in ("guest", "runtime"):
            record("regressions", "dependencies", status + "_to_" + current, i, j)
        elif (current, selected) != (status, image):
            record("changes", "dependencies", "qualified_provider_change", i, j)

    for key, rows in slots.items():
        # Several relocations may share every exported slot field. Cancel
        # equal outcomes first, preserving multiplicity independent of order.
        prior = defaultdict(list)
        for status, provider, i in old_slots.get(key, ()):
            prior[status, provider].append(i)
        unmatched = []
        for status, provider, j in rows:
            if prior[status, provider]:
                prior[status, provider].pop()
                result["unchanged_gaps"] += int(status in GAPS)
            else:
                unmatched.append((status, provider, j))
        remaining = [(s, i) for (s, _), indices in prior.items() for i in indices]
        remaining.sort(key=lambda item: (item[0] in GAPS, item[0] == "terminal"))
        unmatched.sort(key=lambda item: (item[0] in GAPS, item[0] == "terminal"), reverse=True)
        for status, _, j in unmatched:
            previous, i = remaining.pop() if remaining else ("new", None)
            if status in GAPS and previous in GAPS:
                result["unchanged_gaps"] += 1
            elif (status in GAPS or status == "incompatible_provider"
                  or status == "terminal" and previous in ("guest", "runtime")):
                record("regressions", "imports", previous + "_to_" + status, i, j)
            elif i:
                reason = "gap_closed" if previous in GAPS else "qualified_provider_change"
                record("changes", "imports", reason, i, j)

    if not old_calls or not calls:
        record("unavailable", "lookup_events", "no_comparable_required_calls", None, None)
    for key, prior in old_calls.items():
        if "ok" not in prior or "failed" in prior:
            continue
        current = calls.get(key, {})
        if "failed" in current:
            record("regressions", "lookup_events", "required_lookup_failed", prior["ok"], current["failed"])
        elif "fallback" in current:
            record("changes", "lookup_events", "confirmed_fallback", prior["ok"], current["fallback"])
        elif "ok" not in current:
            record("unavailable", "lookup_events", "outcome_unknown", prior["ok"], None)
    return result


def comparison_lines(result):
    lines = ["## Import comparison", "", f"Regressions found {len(result['regressions'])}. "
             f"Existing gaps {result['unchanged_gaps']}. Row numbers start at one after each CSV header.", ""]
    for group in ("regressions", "changes", "unavailable"):
        for row in result[group]:
            lines.append(f"- {group} · {row['reason']} · {row['table']}.csv "
                         f"baseline {row['before'] or '—'} → current {row['after'] or '—'}")
    return lines + [""]
