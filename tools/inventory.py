"""Generate a private, static VideoOut import inventory. See inventory.md."""
import argparse
from collections import Counter
import csv
import hashlib
import json
from pathlib import Path
import re
import subprocess

from inventory_profile import BACKING, NAMES, OWNER, SERVICES, Identity, registry


def require(condition, message):
    if not condition:
        raise ValueError(message)


def lookup(report, table, index):
    require(type(index) is int and 0 <= index < len(report[table]), "invalid " + table + " index")
    return report[table][index]


def imports(report):
    """Resolve importer-local suffixes using the loader's validated native tags."""
    tags = {}
    counts = Counter((b["module"], str(b["type"])) for b in report["bindings"])
    for image in report["modules"]:
        importer = image["name"]
        require(image["relocation_counts"].get("7", 0) == counts[importer, "7"], "lost lazy slots")
        for dep in image["dependency_requirements"]:
            native = dep["native_import"]
            require(dep["runtime_provider"] == "stateless", "unexpected provider")
            for index in native["bindings"]:
                b = lookup(report, "bindings", index)
                require(b["module"] == importer and index not in tags, "conflicting import tags")
                tags[index] = (image["abi"], dep["dependency"], native)
    return tags


def resolve(report, index, tag):
    b = report["bindings"][index]
    if "diagnostics" in report:
        diag = lookup(report, "diagnostics", b["diagnostic"])
        require(b.keys().isdisjoint(diag), "overlapping compact diagnostic")
        b = {**b, **diag}
    required = lookup(report, "required_identities", b["required"])
    evidence = required["evidence"]
    if "provenance" in report:
        evidence = lookup(report, "provenance", evidence)
    abi, dependency, native = tag
    version = f'{native["module_bits"]}/{native["library_bits"]}'
    raw = b["symbol"]
    require(re.fullmatch(r"[a-zA-Z0-9+\-]{11}#[A-Z]#[A-Z]", raw)
            and raw[11:] == native["suffix"], "invalid native symbol")
    expected = dict(module=dependency, abi=abi, version=version, kind="function", identifier=raw)
    require(all(required[k] == v for k, v in expected.items()), "identity or version mismatch")
    require(evidence == dict(module="import_descriptor", version="import_descriptor", abi="e_ident",
                             kind="JUMP_SLOT", identifier="dynsym"), "missing typed evidence")
    require(b["addend"] == 0 and type(b["target"]) is int and b["target"] >= 0, "invalid lazy slot")
    key = Identity(dependency, native["module"], native["library"], abi, version, "function", raw[:11])
    address = None
    if b["deferred"]:
        require(b["decision"] == "deferred" and b["selected"] is None and not b["provider"]
                and b.get("policy", report.get("deferred_policy")) == "stop_before_use",
                "unsafe deferred policy")
        require(lookup(report, "evidence_sets", b["missing_evidence"]) == ["provider"],
                "incomplete deferred identity")
    else:
        selected = lookup(report, "selected_providers", b["selected"])
        address = selected["address"]
        require(b["decision"] == "bound" and b["provider"] == selected["source"] == "runtime"
                and selected["identity"] == expected and type(address) is int and address == b["value"],
                "conflicting provider or version")
    return key, address, dict(importer=b["module"], slot=b["target"], symbol=raw, evidence=evidence,
                              symbol_index=required["symbol_index"], reason=b["reason"])


def classify(key, address, handlers):
    require(key.module in OWNER and key.library and key.dependency, "unclassified module")
    known = handlers.get(key)
    contract = None
    if address is not None:
        require(address == (known["trap"] if known else BACKING.get(key)), "unregistered provider or trap collision")
        contract = known
    name, evidence = NAMES.get(key, (None, None))
    if known:
        name, evidence = known["name"], known["evidence"]
    flags = []
    if key.version != "257/1":
        flags.append("unmatched_version")
    if key.abi != 0x209:
        flags.append("unmatched_abi")
    return dict(identity=key._asdict(), owner=OWNER[key.module], name=name, name_evidence=evidence,
                trap=address, deferred=address is None, callable=bool(contract), contract=contract,
                policy=contract["policy"] if contract else "diagnostic_stop", slots=[],
                flags=flags,
                observed_calls=0, verified_returns=0)


def totals(entries):
    return dict(slots=sum(len(e["slots"]) for e in entries), identities=len(entries),
                deferred_slots=sum(len(e["slots"]) for e in entries if e["deferred"]),
                deferred_identities=sum(e["deferred"] for e in entries),
                callable_identities=sum(e["callable"] for e in entries),
                diagnostic_identities=sum(not e["callable"] for e in entries),
                observed_calls=sum(e["observed_calls"] for e in entries),
                verified_returns=sum(e["verified_returns"] for e in entries))


def inventory(report, revision, digest, previous=None, observations=None, pinned=False):
    require(report["schema_version"] == 1 and report["track"] == "check" and report["executed"] is False
            and report.get("dispatch_count", 0) == 0 and report["blockers"] == ["backend_unqualified"],
            "expected static native preflight")
    require(re.fullmatch("[a-f0-9]{64}", digest) and revision.strip(), "invalid source digest or revision")
    for deferred, table in [(True, "deferred_calls"), (False, "startup_writes")]:
        require(report[table] == [i for i, b in enumerate(report["bindings"]) if b["deferred"] is deferred],
                "incomplete binding partition")
    handlers = registry(SERVICES)
    tags = imports(report)
    records = {}
    for index, b in enumerate(report["bindings"]):
        require(type(b["deferred"]) is bool, "invalid deferred flag")
        if b["type"] != 7:
            require(b["deferred"] is False, "deferred eager relocation")
            continue
        require(index in tags, "unclassified lazy import")
        key, address, slot = resolve(report, index, tags[index])
        if key not in records:
            records[key] = classify(key, address, handlers)
        record = records[key]
        require(record["trap"] == address, "conflicting providers")
        record["slots"].append(slot)
    require(records, "no lazy slots")
    entries = sorted(records.values(), key=lambda e: (e["identity"]["module"], Identity(**e["identity"])))
    dynamic = []
    if observations is not None:
        require(observations["source_sha256"] == digest and observations["revision"] == revision and
                observations["profile"] == "video_out", "unrelated observations")
        dynamic = observations["dynamic"]
        require(isinstance(dynamic, list), "invalid dynamic discovery list")
        for row in observations["calls"]:
            record = records[Identity(**row["identity"])]
            calls, returned = row["observed_calls"], row["verified_returns"]
            require(type(calls) is int and type(returned) is int and 0 <= returned <= calls and
                    (not returned or record["callable"]), "invalid call evidence")
            record["observed_calls"] += calls
            record["verified_returns"] += returned
    summary = totals(entries)
    if pinned:
        require(summary["slots"] == 406 and summary["deferred_slots"] == 396 and
                summary["deferred_identities"] == 396 and not any(e["flags"] for e in entries) and
                {k for k, v in records.items() if not v["deferred"]} == handlers.keys() | BACKING.keys(),
                "unexpected pinned VideoOut profile")
    families = {owner: totals([e for e in entries if e["owner"] == owner])
                for owner in sorted(set(OWNER.values()))}
    changes = None
    if previous is not None:
        require(previous["profile"] == "video_out" and previous["source_sha256"] == digest,
                "unrelated previous inventory")
        changes = {owner: {k: n - previous["families"][owner][k] for k, n in values.items()}
                   for owner, values in families.items()}
    return dict(schema_version=1, revision=revision, profile="video_out", source_sha256=digest,
                executed=False, dispatch_count=0, totals=summary, families=families, changes=changes,
                registry=entries, dynamic=dynamic)


def export(data, output):
    output = output.resolve()
    require(not any((p / ".git").exists() for p in (output, *output.parents)),
            "inventory output must be outside Git")
    output.mkdir(mode=0o700)
    (output / "inventory.json").write_text(json.dumps(data, sort_keys=True, indent=2) + "\n", encoding="utf8")
    fields = ["revision", "profile", "source_sha256"]
    columns = ["owner", "name", "name_evidence", "trap", "deferred", "callable", "policy"]
    with (output / "inventory.csv").open("w", newline="", encoding="utf8") as stream:
        writer = csv.writer(stream)
        writer.writerow([*fields, *Identity._fields, *columns, "flags", "importer", "slot", "symbol",
                         "symbol_index", "reason", "evidence"])
        for entry in data["registry"]:
            for slot in entry["slots"]:
                writer.writerow([*(data[f] for f in fields), *Identity(**entry["identity"]),
                                 *(entry[f] for f in columns), ",".join(entry["flags"]),
                                 slot["importer"], slot["slot"],
                                 slot["symbol"], slot["symbol_index"], slot["reason"],
                                 json.dumps(slot["evidence"], sort_keys=True)])


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def read(path):
    return json.loads(path.read_bytes()) if path else None


def probe(executable, image):
    digest = sha256(image)
    try:
        report = json.loads(subprocess.check_output([executable.resolve(), image], timeout=60))
    finally:
        require(digest == sha256(image), "source changed")
    return digest, report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--probe", type=Path)
    source.add_argument("--report", type=Path)
    parser.add_argument("--image", type=Path)
    parser.add_argument("--digest")
    parser.add_argument("--revision", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--observations", type=Path)
    args = parser.parse_args()
    try:
        if args.probe:
            require(args.image and args.digest is None, "--probe requires --image only")
            digest, report = probe(args.probe, args.image)
        else:
            require(args.digest and args.image is None, "--report requires --digest only")
            digest, report = args.digest, read(args.report)
        data = inventory(report, args.revision, digest, read(args.previous), read(args.observations),
                         pinned=bool(args.probe))
        export(data, args.output)
        print(json.dumps(data["totals"], sort_keys=True))
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
