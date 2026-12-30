"""Read opt-in scoped image diagnostics without reading guest memory or copying log text."""
from __future__ import annotations

import csv
import re

GUARDS = {
    "protect": "The input must be readable, disjoint from commands and protected before writes.",
    "pin_array": "Array pinning requires an open journal with no staged writes.",
    "ordered_source": "A read without a complete staged producer needs a single mapping.",
    "dcc_copy": "A compressed copy needs a single readable source disjoint from commands.",
    "dcc_layout": "Both padded plane sizes must match the layout in an open journal.",
    "dcc_command_alias": "The plane must be disjoint from every command segment.",
    "dcc_map_bounds": "Plane parts need aligned ends and GPU access permissions.",
    "dcc_gap": "Adjacent mappings must meet at the next expected byte.",
    "dcc_incomplete": "Coverage must reach the end of the plane.",
    "dcc_reservation": "Split planes need one reservation spanning both planes.",
    "ordered_read": "The range must be valid, GPU-readable and disjoint from commands in an open journal.",
    "copy_slice": "A split slice needs 64 KiB alignment, valid bounds and a size of at most 4 MiB.",
}
ORDERED = set("""
    draw_index draw_selector draw_descriptor draw_vertex vertex_buffer pixel_buffer extended_table
    draw_image move_uniform move_lookup move_source ordered_image
""".split())
TARGETS = {"draw_target", "dcc_target", "draw_rg16"}
ROLES = ORDERED | TARGETS | {"draw_array", "dcc_sample", "copy_slice", "dcc_copy_color", "dcc_copy_keys"}
FACTS = "ordinal ref bytes valid owners readable writable align misaligned gap tail covered whole gpu reserved alias closed writes prior tile".split()
COUNTS = {"ordinal", "ref", "bytes", "owners", "readable", "writable", "align", "misaligned", "writes"}
RECORDS = {"INDEXED_JOB", "IMAGE_PAIR", "IMAGE_RANGE", "IMAGE_UNKNOWN", "IMAGE_SCAN_END",
           "IMAGE_GUARD", "IMAGE_TARGET"}
MAX_LOG = 128 << 20
MAX_RECORDS = 200_000


def parse(line):
    """Reject duplicate fields and arbitrary text. Only typed fields enter reports."""
    kind, *parts = line.split()
    fields = {}
    for part in parts:
        key, sep, value = part.partition("=")
        if not sep or key in fields:
            raise ValueError
        if key in ("sha256", "link_sha256"):
            if not re.fullmatch("[a-f0-9]{64}", value):
                raise ValueError
        elif key == "site":
            if not re.fullmatch("[a-z][a-z0-9_]{0,47}", value):
                raise ValueError
        else:
            if not re.fullmatch("[0-9]{1,20}", value) or int(value) >= 1 << 64:
                raise ValueError
            value = int(value)
        fields[key] = value
    if kind == "INDEXED_JOB":
        required = {"draws", "dispatches", "linked"}
        if set(fields) != required:
            required.update(("queue", "sequence", "sha256"))
            if fields["linked"]:
                required.add("link_sha256")
            if not fields["queue"] or not fields["sequence"]:
                raise ValueError
        if fields["linked"] > 1:
            raise ValueError
    elif kind == "IMAGE_SCAN_END":
        required = set()
    elif kind == "IMAGE_UNKNOWN":
        required = {"site", "ordinal"}
    elif kind == "IMAGE_PAIR":
        required = {"site", "ordinal", "layout", "reserved"}
        if fields["site"] not in ("dcc_sample", "dcc_target") or max(fields["layout"], fields["reserved"]) > 1:
            raise ValueError
    else:
        required = set(FACTS) | {"site"}
        if fields["site"] not in (ROLES if kind == "IMAGE_RANGE" else GUARDS):
            raise ValueError
        if any(fields[k] > 1 for k in set(FACTS) - COUNTS):
            raise ValueError
        if max(fields[k] for k in ("readable", "writable", "misaligned")) > fields["owners"]:
            raise ValueError
    if set(fields) != required:
        raise ValueError
    return kind, fields


def candidates(f, pair):
    """Range projections are conditional. An earlier complete staged write may supply the read."""
    role = f["site"]
    if role in TARGETS:
        return
    if role == "dcc_sample":
        if f["closed"] or not pair["layout"]:
            yield "dcc_layout"
        if f["alias"]:
            yield "dcc_command_alias"
        if f["misaligned"] or f["readable"] != f["owners"]:
            yield "dcc_map_bounds"
        if f["gap"]:
            yield "dcc_gap"
        if f["tail"]:
            yield "dcc_incomplete"
        if f["owners"] > 1 and not pair["reserved"]:
            yield "dcc_reservation"
        return
    invalid = f["closed"] or not f["valid"] or f["alias"]
    if role == "copy_slice" and not f["whole"] and not f["prior"]:
        if invalid or not f["tile"] or f["bytes"] > 4 << 20:
            yield "copy_slice"
        if not f["covered"]:
            yield "scoped_copy_unmapped_range"
        if not f["reserved"]:
            yield "scoped_copy_split_mapping"
        if f["readable"] != f["owners"]:
            yield "scoped_copy_invalid_tile_owner"
    elif role in ("dcc_copy_color", "dcc_copy_keys"):
        if invalid or not f["whole"] or not f["gpu"]:
            yield "dcc_copy"
    elif role == "draw_array":
        if f["closed"] or f["writes"]:
            yield "pin_array"
        if invalid or f["writes"] or not f["whole"] or not f["gpu"] or f["readable"] != 1:
            yield "protect"
    else:
        if invalid or not f["gpu"]:
            yield "ordered_read"
        if not f["whole"] and not f["prior"]:
            yield "ordered_source"


def read_trace(path):
    """Read a session log once. Legacy guards can follow IMAGE_SCAN_END."""
    jobs, errors, current = [], [], None
    if path.is_symlink() or not path.is_file() or path.stat().st_size > MAX_LOG:
        raise ValueError("Expected a regular ownership log up to 128 MiB")
    records = 0
    generic_failure = False
    with path.open("rb") as stream:
        for line in stream:
            if stream.tell() > MAX_LOG:
                raise ValueError("Ownership log grew beyond its limit")
            if b'invalid_scoped_image_input' in line and re.search(
                    rb'"reason"\s*:\s*"invalid_scoped_image_input"', line):
                generic_failure = True
            if not line.startswith((b"INDEXED_JOB", b"IMAGE_")):
                continue
            prefix = line.split(None, 1)[0].decode("ascii", "replace")
            if prefix not in RECORDS:
                continue
            records += 1
            if records > MAX_RECORDS:
                raise ValueError("Too many ownership records")
            if prefix == "INDEXED_JOB":
                current = None
            try:
                if len(line) > 2048:
                    raise ValueError
                kind, f = parse(line.decode("ascii"))
                if kind == "INDEXED_JOB":
                    current = dict(identity=f, ended=False, ranges=[], observed=[], unknown=[])
                    jobs.append(current)
                    pairs = {}
                elif kind in ("IMAGE_GUARD", "IMAGE_TARGET"):
                    if current is None:
                        # Older standalone guard logs have no job boundaries or identities.
                        current = dict(identity={}, ended=False, ranges=[], observed=[], unknown=[])
                        jobs.append(current)
                    current["observed"].append(dict(f, target=kind == "IMAGE_TARGET"))
                elif current is None or not current["identity"] or current["ended"]:
                    raise ValueError
                elif kind == "IMAGE_SCAN_END":
                    current["ended"] = True
                    for role, ordinal in pairs:
                        current["unknown"].append(dict(site=role, ordinal=ordinal))
                elif kind == "IMAGE_UNKNOWN":
                    current["unknown"].append(f)
                elif kind == "IMAGE_PAIR":
                    key = f["site"], f["ordinal"]
                    if key in pairs:
                        raise ValueError
                    pairs[key] = (f, {65536, 4096})
                else:
                    pair = None
                    if f["site"] in ("dcc_sample", "dcc_target"):
                        key = f["site"], f["ordinal"]
                        pair, pending = pairs[key]
                        pending.remove(f["align"])
                        if not pending:
                            del pairs[key]
                        f.update(pair_layout=pair["layout"], pair_reserved=pair["reserved"])
                    current["ranges"].append(dict(f, candidates=list(candidates(f, pair))))
            except (ValueError, KeyError):
                if not errors:
                    errors.append("malformed_trace")
    if generic_failure and not jobs:
        errors.append("invalid_scoped_image_input_without_guard")
    return jobs, errors


def summarize(trace, capture=None, link_digest=None, all_findings=False):
    jobs, errors = trace
    result = dict(status="unavailable", jobs=0, ranges=[], rejections=[], unresolved=[])
    ranges, hits, unknown = (result[k] for k in ("ranges", "rejections", "unresolved"))

    def gap(reason, **more):
        unknown.append(dict(reason=reason, **more))

    for error in errors:
        gap(error)
    if not jobs:
        gap("no_ownership_records")
        return result
    if capture is not None:
        fields = ("queue", "sequence", "sha256")
        matches = [j for j in jobs if all(j["identity"].get(k) == capture[k] for k in fields)]
        if not matches:
            gap("unidentified_jobs" if all("sha256" not in j["identity"] for j in jobs) else "capture_mismatch")
            return result
        jobs = [j for j in matches if j["identity"].get("link_sha256") == link_digest]
        if len(jobs) != 1:
            gap("ambiguous_identity" if jobs else "link_mismatch")
            return result
    result["jobs"] = len(jobs)
    for index, job in enumerate(jobs, 1):
        if not job["ended"]:
            gap("incomplete_scan", job=index)
        if not job["ranges"] and not job["observed"]:
            gap("no_range_evidence", job=index)
        for item in job["unknown"]:
            gap("unresolved_range", job=index, role=item["site"], ordinal=item["ordinal"])
        first = True
        refs = {}
        for f in job["ranges"]:
            role = f["site"]
            refs.setdefault(f["ref"], set()).add((role, f["ordinal"]))
            ranges.append(dict(job=index, **f))
            for guard in f["candidates"]:
                if all_findings or first:
                    hits.append(dict(job=index, evidence="predicted", guard=guard, role=role,
                                     ordinal=f["ordinal"], ref=f["ref"], target=False))
                first = False
        for event in job["observed"]:
            roles = refs.get(event["ref"], set())
            exact = {pair for pair in roles if pair[1] == event["ordinal"]}
            if "sha256" in job["identity"]:
                roles = exact
            role, ordinal = next(iter(roles)) if len(roles) == 1 else ("ambiguous" if roles else "unknown", None)
            hits.append(dict(job=index, evidence="observed", guard=event["site"], role=role, ordinal=ordinal,
                             ref=event["ref"], target=event["target"], facts=event))
    result["status"] = "trace_only" if capture is None else "incomplete" if unknown else "matched"
    return result


def markdown(data):
    ranges = data["ranges"]
    targets = sum(row["site"] in TARGETS for row in ranges)
    lines = ["## Image ownership", "",
             f"Evidence status is `{data['status']}`. Checked {len(ranges)-targets} input ranges and {targets} targets.", ""]
    for r in data["rejections"]:
        at = f" at ordinal {r['ordinal']}" if r["ordinal"] is not None else ""
        kind = "target " if r["target"] else ""
        description = GUARDS.get(r["guard"], "")
        lines.append(f"- {r['evidence'].capitalize()} {kind}`{r['guard']}` for `{r['role']}`{at} "
                     f"in job {r['job']}. {description}".rstrip())
        if "facts" in r:
            f = r["facts"]
            lines.append(f"  The range spans {f['bytes']} bytes across {f['owners']} mappings, "
                         f"with {f['readable']} GPU-readable parts.")
    for r in data["unresolved"]:
        lines.append(f"- Unknown · `{r['reason']}`" + (f" for `{r['role']}`" if "role" in r else ""))
    if not data["unresolved"] and not data["rejections"]:
        lines.append("No rejections or predicted failures in the recorded checks.")
    lines += ["", "Predictions depend on reaching the read and on any earlier staged writes. "
              "Only an observed guard records an actual rejection. Trace-only results have no verified capture association.", ""]
    return "\n".join(lines)


def save_tables(out, data):
    for key, columns in (("ownership", ["job", "site"] + FACTS + ["pair_layout", "pair_reserved", "candidates"]),
                         ("rejections", ["job", "evidence", "guard", "role", "ordinal", "ref", "target"]),
                         ("unresolved", ["job", "reason", "role", "ordinal"])):
        with (out / (key + ".csv")).open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, columns, extrasaction="ignore")
            writer.writeheader()
            for item in data["ranges" if key == "ownership" else key]:
                row = dict(item)
                if "candidates" in row:
                    row["candidates"] = " ".join(row["candidates"])
                writer.writerow(row)
