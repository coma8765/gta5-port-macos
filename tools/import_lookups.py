"""Join one bounded plugin trace to static lookup hints, without changing loader decisions."""

import json
from collections import defaultdict
from pathlib import Path


def _guest(name):
    return name.removeprefix("/app0/")


def _decode(data):
    try:
        return json.loads(data)
    except RecursionError as exc:
        raise ValueError("Lookup JSON nesting too deep") from exc


def _events(path):
    prefix = b"PLUGIN_LOOKUP "
    outcomes = ("ok", "missing", "absent", "busy", "fault", "invalid", "exhausted", "ambiguous", "error")
    text = ("importer", "module", "symbol", "provider", "op", "outcome")
    numbers = {"seq": 4096, "event": 2**64 - 1, "thread": 2**32 - 1, "offset": 2**64 - 1,
               "handle": 2**32 - 1, "result": 2**32 - 1}
    fields = set(text) | numbers.keys()
    events, truncated = [], False
    remaining = 64 * 1024 * 1024
    with Path(path).open("rb") as stream:
        while line := stream.readline(remaining + 1):
            remaining -= len(line)
            if remaining < 0:
                raise ValueError("Lookup log exceeds the local input limit")
            if not line.startswith(prefix):
                continue
            if len(line) > 32 * 1024:
                raise ValueError("Oversized lookup record")
            item = _decode(line[len(prefix):])
            if truncated:
                raise ValueError("Lookup records after truncation")
            if isinstance(item, dict) and item.get("truncated") is True and len(item) == 1:
                truncated = True
                continue
            if (
                not isinstance(item, dict) or item.keys() != fields
                or any(type(item[k]) is not int or not 0 <= item[k] <= limit for k, limit in numbers.items())
                or any(not isinstance(item[k], str) or len(item[k]) > 1024 for k in text)
                or item["seq"] != len(events) + 1
                or item["op"] not in ("load", "resolve", "unload") or item["outcome"] not in outcomes
                or (item["op"] != "resolve" and item["symbol"])
                or (item["outcome"] == "ok") != (item["result"] < 2**31)
                or (item["outcome"] == "ok" and (not item["module"] or item["provider"] != item["module"]))
                or (item["outcome"] != "ok" and item["provider"])
            ):
                raise ValueError(f"Invalid plugin lookup record {len(events) + 1}")
            item.update(requirement="unknown", fallback_for=0, recovered_by=0)
            events.append(item)
    return events, truncated


def _rules(path):
    if path is None:
        return {}
    with Path(path).open("rb") as stream:
        data = stream.read(1024 * 1024 + 1)
    if len(data) > 1024 * 1024:
        raise ValueError("Lookup policy exceeds 1 MiB")
    rows = _decode(data)
    if not isinstance(rows, list):
        raise ValueError("Expected an array of lookup policies")
    rules = {}
    for row in rows:
        if (
            not isinstance(row, dict) or row.keys() - {"importer", "module", "symbol", "required", "fallback"}
            or type(row.get("required")) is not bool or not isinstance(row.get("fallback", []), list)
            or not isinstance(row.get("symbol", ""), str)
            or not all(isinstance(s, str) and _guest(s)
                       for s in [row.get("importer"), row.get("module"), *row.get("fallback", [])])
        ):
            raise ValueError("Invalid lookup policy")
        key = _guest(row["importer"]), _guest(row["module"]), row.get("symbol", "")
        fallback = [_guest(name) for name in row.get("fallback", [])]
        if key in rules or len({key[1], *fallback}) != 1 + len(fallback):
            raise ValueError("Duplicate lookup policy or fallback")
        rules[key] = row["required"], fallback
    return rules


def _classify(events, rules, truncated):
    # A later success with the same name is insufficient. Only follow an
    # explicit chain of consecutive operations by the same caller and thread.
    threads = defaultdict(list)
    for e in events:
        threads[e["thread"]].append(e)
    failures = []
    for thread in threads.values():
        for i, e in enumerate(thread):
            if e["op"] == "unload" or (e["op"] == "resolve" and not e["symbol"]):
                continue
            importer = _guest(e["importer"])
            rule = rules.get((importer, _guest(e["module"]), e["symbol"]))
            if not rule:
                continue
            required, fallback = rule
            e["requirement"] = "required" if required else "optional"
            if e["outcome"] == "ok":
                continue
            incomplete = False
            for j, module in enumerate(fallback, i + 1):
                if j == len(thread):
                    incomplete = truncated
                    break
                alt = thread[j]
                if (
                    _guest(alt["importer"]) != importer or _guest(alt["module"]) != module
                    or alt["op"] != e["op"] or alt["symbol"] != e["symbol"]
                    or alt["event"] <= thread[j - 1]["event"]
                ):
                    break
                alt["fallback_for"] = e["seq"]
                if alt["outcome"] == "ok":
                    e["recovered_by"] = alt["seq"]
                    break
            if required and not e["recovered_by"] and not incomplete:
                failures.append(e["seq"])
    return sorted(failures)


def correlate(candidates, log_path, policy_path=None):
    """Keep load evidence distinct from an actual symbol request on a guest handle."""
    events, truncated = _events(log_path)
    failures = _classify(events, _rules(policy_path), truncated)
    modules, requests = defaultdict(set), defaultdict(list)
    for e in events:
        if not e["module"] or e["op"] == "unload" or (e["op"] == "resolve" and not e["symbol"]):
            continue
        importer, module = _guest(e["importer"]), _guest(e["module"])
        name = module.rsplit("/", 1)[-1]
        modules[importer, name].add(module)
        # Only extensionless names may omit .prx. A foreign extension
        # carries its own namespace even if the stems coincide.
        if name.endswith(".prx") and "." not in name[:-4]:
            modules[importer, name[:-4]].add(module)
        requests[importer, module, e["symbol"]].append(e["seq"])

    joined = []
    for row in candidates:
        importer, lib = _guest(row["importer"]), _guest(row["library"])
        paths = {lib} if "/" in lib else modules[importer, lib]
        loads, resolves = [], []
        observation = "ambiguous" if len(paths) > 1 else "unobserved"
        if len(paths) == 1:
            (module,) = paths
            loads = requests[importer, module, ""]
            resolves = requests[importer, module, row["function"]]
            if resolves or loads:
                last = events[(resolves or loads)[-1] - 1]
                if last["recovered_by"]:
                    observation = "fallback" if resolves else "load_fallback"
                elif last["outcome"] == "ok":
                    observation = "resolved" if resolves else "loaded"
                else:
                    observation = "failed" if resolves else "load_failed"
        joined.append(dict(row, observation=observation, loads=loads, resolves=resolves))
    return dict(events=events, candidates=joined, required_failures=failures, truncated=truncated)
