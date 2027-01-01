#!/usr/bin/env python3
"""Report missing dependencies and imports using the PS5 emulator's scoped session loader.

From a configured macOS checkout with the ps5_import_probe target built:
    python3 tools/analyze_imports.py /path/to/app --all --out /path/to/new-report
The loader needs the entire application layout, even when eboot.bin is passed.
No downloads, game execution, game code generation or checkout edits.
With --against, the positional input can also be a saved report.json or report directory.
Strict regressions return 3. Otherwise completed scans without required failures return 0.
Inspect admission separately for startup status.
The optional name files label NIDs and never supply provider decisions.
"""

import argparse
import csv
import io
import json
import os
import re
import subprocess
import sys
from collections import Counter, defaultdict
from pathlib import Path

from import_comparison import DEPS, FIELDS, GAPS, IDENTITY, compare, read_report, comparison_lines

BUNDLED = "root importer path decision reason imports eager".split()
PLUGINS = "plugin decision blocker_count first_blocker".split()


def run(cmd, **kwargs):
    process = subprocess.run([str(x) for x in cmd], text=True, capture_output=True, timeout=120, **kwargs)
    if process.returncode:
        raise ValueError(f"{Path(cmd[0]).name} failed ({process.returncode})\n{process.stderr[:1600]}")
    return process.stdout


def check(value, msg):
    if not value:
        raise ValueError(msg)


def scoped(source, build, include_all):
    probe = build / "ps5_inventory_probe"
    helper = build / "ps5_import_probe"
    check(
        probe.is_file() and helper.is_file(),
        "Build ps5_import_probe in the specified CMake build directory first.",
    )
    env = os.environ.copy()
    env.pop("PS5_IMPORT_REPORT", None)
    standard = subprocess.run(
        [str(probe), "--startup", str(source)], capture_output=True, text=True, timeout=120, env=env
    )
    check(
        standard.returncode in (0, 1) and standard.stdout.strip(),
        "The project startup probe did not produce a report.",
    )
    control = json.loads(standard.stdout)
    check(
        control.get("profile") == "scoped" and control.get("executed") is False,
        "Expected a static scoped inventory.",
    )
    command = [helper, source] + (["--all"] if include_all else [])
    rows = list(csv.reader(io.StringIO(run(command, env=env))))
    check(rows and all(rows) and rows[-1][0] in {"done", "error"}, "Incomplete native probe output.")
    return control, rows


def names_for(repo, stubs, reuse, wanted):
    """Names are display annotations only. Never match by NID across unrelated libraries."""
    matches = defaultdict(set)

    def add(library, nid, name):
        if name and name != "unknown":
            matches[library, nid].add(name)

    for src in [repo / "docs/testing/animal-well-services.csv", reuse]:
        if src is None or not src.is_file():
            continue
        with src.open(encoding="utf-8-sig", newline="") as f:
            for r in csv.DictReader(f):
                add(r["library"], r["nid"].lstrip("'"), r["function"])
    if stubs:
        for lib in wanted:
            base = re.sub(r"(?:\.native|_native)$", "", lib)
            if not re.fullmatch(r"[a-zA-Z0-9_]+", base):
                continue
            file = stubs / (base + ".txt")
            if not file.is_file() or file.is_symlink():
                continue
            with file.open(encoding="utf-8-sig") as f:
                for raw in f:
                    if len(raw) > 12 and raw[11] == " ":
                        add(lib, raw[:11], raw[12:].strip())
    return {k: next(iter(s)) for k, s in matches.items() if len(s) == 1}


def analyze(control, rows, repo, stubs, reuse, include_all=False, trace_root=None):
    report = {
        "executed": False,
        "profile": "scoped",
        "startup_probe": control,
        "inventory_complete": False,
        "blockers": [],
        "images": [],
        "dependencies": [],
        "imports": [],
        "unresolved": [],
        "providers": [],
    }
    tags = defaultdict(list)
    for kind, *fields in rows:
        tags[kind].append(fields)
    report["blockers"] = [x[0] for x in tags["blocker"]]
    if tags["error"]:
        stage, reason = tags["error"][0]
        report.update(stop_stage=stage, stop_reason=reason)
        if reason not in report["blockers"]:
            report["blockers"].append(reason)
        if reason == "missing_native_libc":
            report["missing_required_file"] = "sce_module/libc.prx"
        return report
    def records(tag, keys, *numeric):
        result = []
        for fields in tags[tag]:
            check(len(fields) == len(keys), "Unexpected native probe format")
            record = dict(zip(keys, fields))
            for key in numeric:
                record[key] = int(record[key])
            result.append(record)
        return result

    dep = report["dependencies"] = records("dep", DEPS)
    data = report["imports"] = records("import", FIELDS)
    report["bundled_providers"] = records("bundled", BUNDLED, "imports", "eager")
    if include_all:
        report["plugin_plans"] = records("plugin", PLUGINS, "blocker_count")
    names = names_for(repo, stubs, reuse, {r["library"] for r in data})
    bad = Counter(x[0] for x in tags["rejected"])
    tls = Counter(x[0] for x in tags["tls"])
    eager = set()
    by_provider = defaultdict(list)
    by_image = defaultdict(list)
    by_id = defaultdict(list)
    for r in data:
        r["function"] = names.get((r["library"], r["nid"]), "")
        by_provider[r["dependency"]].append(r)
        by_image[r["importer"]].append(r)
        if r["timing"] == "eager" and r["status"] in GAPS:
            eager.add((r["importer"], r["symbol_index"]))
        if r["status"] in GAPS:
            by_id[(r["status"], *(r[k] for k in IDENTITY))].append(r)
    for key, slots in by_id.items():
        first = slots[0]
        uses = Counter(s["importer"] for s in slots)
        report["unresolved"].append(
            dict(
                status=key[0],
                **dict(zip(IDENTITY, key[1:])),
                function=first["function"],
                slots=len(slots),
                eager_slots=sum(s["timing"] == "eager" for s in slots),
                importers=" | ".join(f"{k} ({n})" for k, n in sorted(uses.items())),
                reason=" | ".join(sorted({s["reason"] for s in slots})),
            )
        )
    report["unresolved"].sort(
        key=lambda r: (
            r["status"] == "deferred",
            r["function"] != "__tls_get_addr",
            -r["slots"],
            r["dependency"],
            r["function"],
            r["nid"],
        )
    )
    defs = defaultdict(list)
    for r in dep:
        defs[r["dependency"]].append(r)
        if r["resolution"] in ("runtime", "guest"):
            r["candidate_note"] = ""

    def numbers(slots):
        return dict(
            import_slots=len(slots),
            eager=sum(r["timing"] == "eager" for r in slots),
            deferred=sum(r["status"] == "deferred" for r in slots),
            deferred_identities=len(
                {tuple(r[k] for k in IDENTITY) for r in slots if r["status"] == "deferred"}
            ),
            terminal=sum(r["status"] == "terminal" for r in slots),
            rejected_imports=sum(r["status"] in ("rejected", "unresolved") for r in slots),
        )

    for (name,) in tags["module"]:
        report["images"].append(
            dict(
                image=name,
                **numbers(by_image[name]),
                rejected_relocations=bad[name],
                tls_module_relocations=tls[name],
            )
        )
    for name in sorted(defs):
        entries = defs[name]
        resolutions = {x["resolution"] for x in entries}
        report["providers"].append(
            dict(
                dependency=name,
                resolution=" | ".join(sorted(resolutions)),
                importers=len(entries),
                **numbers(by_provider[name]),
            )
        )
    report["providers"].sort(key=lambda p: (-p["deferred"], p["dependency"]))
    deferred = [r for r in report["unresolved"] if r["status"] == "deferred"]
    identified = sum(bool(r["function"]) for r in deferred)
    rejected = sum(bad.values())
    missing = sorted({r["dependency"] for r in dep if r["resolution"] == "missing"})
    unqualified = [r for r in dep if r["resolution"] not in ("runtime", "guest")]
    n = numbers(data)
    report.update(
        inventory_complete=True,
        missing_dependencies=missing,
        unqualified_dependencies=sorted({r["dependency"] for r in unqualified}),
        totals=dict(
            **n,
            mapped_images=len(tags["module"]),
            dependencies=len(defs),
            dependency_edges=len(dep),
            missing_dependencies=len(missing),
            unqualified_edges=len(unqualified),
            unresolved_eager_symbols=len(eager),
            rejected_relocations=rejected,
            import_identities=len({tuple(r[k] for k in IDENTITY) for r in data}),
            deferred_dependencies=sum(p["deferred"] > 0 for p in report["providers"]),
            named_deferred_identities=identified,
            unknown_deferred_names=len(deferred) - identified,
        ),
    )
    checks = {
        "deferred_slots": n["deferred"],
        "rejected_slots": rejected,
        "unresolved": len(eager),
        "unqualified_dependencies": len(unqualified),
        "eager_slots": sum(r["timing"] == "eager" and r["status"] not in GAPS for r in data),
    }
    for k, v in checks.items():
        check(control.get(k) == v, f"Startup probe disagreement on {k}: {control.get(k)} vs {v}")
    report["checked_against_project_probe"] = True
    if include_all:
        optional(report, tags, repo, stubs, reuse, trace_root)
    return report


# File-backed matches are candidates only. startup_probe remains authoritative.
REQUEST = FIELDS[:11]
OPTIONAL = [*REQUEST, "function", "catalog_matches", "bundled_matches", "group", "resolution"]
LOOKUP = ["importer", "library", "function", "sites", "resolution", "candidates"]
REFERENCES = ["importer", "dependency", "library", "nid", "function", "symbol_index", "sites"]


def identity(row):
    return tuple(row[k] for k in IDENTITY)


def optional(report, tags, repo, stubs, reuse, trace_root):
    known = {identity(r) for r in report["imports"]}
    catalog = Counter()
    bundled = defaultdict(list)
    for origin, *fields in tags["offer"]:
        check(len(fields) == len(IDENTITY), "Unexpected export record")
        key = tuple(fields)
        if origin == "runtime":
            catalog[key] += 1
        else:
            bundled[key].append(origin)
    check(all(len(fields) == len(REQUEST) for fields in tags["request"]), "Unexpected import record")
    wanted = {r[3] for r in tags["request"]}
    labels = names_for(repo, stubs, reuse, wanted)
    names = sorted(row[0] for row in tags["candidate"])
    warnings = [dict(image=path, reason=reason) for path, reason in tags["warning"]]
    # Attribute a shared identity to the first applicable group regardless of scan order.
    groups = ("application", "support")
    requests = []
    for fields in tags["request"]:
        req = dict(zip(REQUEST, fields))
        key = identity(req)
        group = "support" if req["importer"].startswith("sce_module/") else "application"
        files = sorted(bundled.get(key, []))
        if catalog[key] > 1:
            status = "ambiguous_runtime"
        elif catalog[key]:
            status = "catalog_match"
        elif len(files) > 1:
            status = "ambiguous_file"
        elif files:
            status = "bundled_export"
        else:
            status = "unmatched"
        req.update(
            function=labels.get((req["library"], req["nid"]), ""),
            catalog_matches=catalog[key],
            bundled_matches=" | ".join(files),
            group=group,
            resolution=status,
        )
        requests.append(req)
    counts = {}
    for group in groups:
        current = [r for r in requests if r["group"] == group]
        new = [r for r in current if identity(r) not in known]
        unmatched = [r for r in new if r["resolution"] == "unmatched"]
        counts[group] = dict(
            new_unmatched=len({identity(r) for r in unmatched}),
            new_unmatched_eager=len({identity(r) for r in unmatched if r["timing"] == "eager"}),
            new_bundled=len({identity(r) for r in new if r["resolution"] == "bundled_export"}),
            new_ambiguous=len({identity(r) for r in new if r["resolution"].startswith("ambiguous")}),
        )
        known.update(identity(r) for r in current)
    available = {dep for (dep,) in tags["catalog"]}
    available.update(Path(n).name for n in names + [i["image"] for i in report["images"]])
    report["additional_images"] = names
    report["additional_imports"] = requests
    report["additional_totals"] = counts
    report["scan_warnings"] = warnings
    report["additional_dependencies"] = [
        dict(importer=img, dependency=dep, candidate=dep in available) for img, dep in tags["needs"]
    ]
    if trace_root is not None:
        from import_trace import scan

        scan(report, tags, trace_root)
    report["additional_complete"] = not report["scan_warnings"]


def extra_summary(report):
    if "additional_totals" not in report:
        return []
    lines = [
        "## Additional images",
        "",
        "These are static candidates outside the startup plan. A matching file may need its own imports. "
        "Counts exclude earlier groups in order of startup, application plugins, then support libraries.",
        "",
        "| Group | New unmatched | Of which eager | Bundled export only | Ambiguous |",
        "|---|---:|---:|---:|---:|",
    ]
    for group, count in report["additional_totals"].items():
        lines.append(
            f"| {group} | {count['new_unmatched']} | {count['new_unmatched_eager']} | "
            f"{count['new_bundled']} | {count['new_ambiguous']} |"
        )
    lines += ["", "Inspected " + str(len(report["additional_images"])) + " additional images."]
    if report["plugin_plans"]:
        blocked = [r for r in report["plugin_plans"] if r["blocker_count"]]
        lines += ["", f"Of {len(report['plugin_plans'])} independent plugin plans, {len(blocked)} were blocked."]
        for r in blocked:
            lines.append(f"- `{md(r['plugin'])}` stopped at `{md(r['first_blocker'])}`.")
    for r in report["additional_dependencies"]:
        if not r["candidate"]:
            lines.append(
                f"- No catalog or file candidate for `{md(r['dependency'])}` in `{md(r['importer'])}`."
            )
    for warning in report["scan_warnings"]:
        lines.append(f"- Incomplete scan of `{md(warning['image'])}` ({md(warning['reason'])}).")
    if "lookups" in report:
        lines += [
            "",
            "## Static reference candidates",
            "",
            f"Found {sum(r['sites'] for r in report['lookups']):,} possible lookup sites "
            f"for {len({(r['library'], r['function']) for r in report['lookups']}):,} distinct library and function pairs.",
            "",
            "Byte patterns and IL2CPP descriptors alone cannot establish execution or fallback.",
            "",
            "| Lookup library | Distinct names | Sites | Without a matching export |",
            "|---|---:|---:|---:|",
        ]
        for lib in sorted({r["library"] for r in report["lookups"]}):
            rows = [r for r in report["lookups"] if r["library"] == lib]
            missing = {r["function"] for r in rows if r["resolution"] != "name_match"}
            lines.append(
                f"| {md(lib)} | {len({r['function'] for r in rows})} | "
                f"{sum(r['sites'] for r in rows)} | {len(missing)} |"
            )
        lines += ["", "See lookups.csv for dynamic names and references.csv for potential direct transfers."]
    if "lookup_evidence" in report:
        evidence = report["lookup_evidence"]
        rows = evidence["candidates"]
        lines += [
            "",
            "## Observed plugin calls",
            "",
            f"The supplied log contains {len(evidence['events'])} completed calls. "
            f"{sum(bool(r['resolves']) for r in rows)} of {len(rows)} descriptor groups match a symbol request. "
            f"{len(evidence['required_failures'])} required calls failed without a confirmed fallback.",
            "",
            "See lookup_events.csv for guest providers and outcomes. lookup_observations.csv links candidate "
            "groups to completion numbers. A load alone cannot confirm that a symbol was requested.",
        ]
        if evidence["truncated"]:
            lines += ["", "**The log reached the event limit.** Later requests and fallbacks are unknown."]
    return lines + [""]


def md(s):
    return (
        str(s)
        .replace("|", r"\|")
        .replace("\n", " ")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
        .replace(chr(96), "")
    )


def summary(report):
    title = report.get("application", "Application")
    lines = [
        f"# {md(title)} · Libraries and imports",
        "",
        "The emulator’s scoped session loader checked the application without running guest code.",
        "",
    ]
    if "comparison" in report:
        lines += comparison_lines(report["comparison"])
    if report.get("checkout"):
        lines += [
            f"Emulator checkout at `{report['checkout'][:12]}`. The admission decision comes from the scoped startup probe.",
            "",
        ]
    if not report["inventory_complete"]:
        lines += [
            f"Inspection stopped at **{md(report['stop_stage'])}** with **{md(report['stop_reason'])}**.",
            "",
            "The import inventory is incomplete. No missing-import count can be inferred.",
        ]
        if report.get("missing_required_file"):
            lines.append("The required file sce_module/libc.prx is missing.")
        return "\n".join(lines) + "\n"
    t = report["totals"]
    p = report["startup_probe"]
    lines += [
        "## Startup",
        "",
        f"**{md(p['admission']).replace('_', ' ').capitalize()}**"
        + (f" at `{md(p['stage'])}` (`{md(p['reason'])}`)." if "reason" in p else "."),
        "",
        f"The plan maps {t['mapped_images']} images and checks {t['dependencies']} distinct dependencies. "
        f"{t['missing_dependencies']} are missing and {t['unqualified_edges']} dependency requests are unqualified. "
        f"The probe found {t['unresolved_eager_symbols']} unresolved eager symbols and {t['rejected_relocations']} rejected relocations.",
        "",
        f"**{t['deferred_identities']} distinct deferred imports** account for **{t['deferred']} slots** across "
        f"{t['deferred_dependencies']} dependencies. {t['named_deferred_identities']} have library-specific name matches. "
        "A deferred call can stop execution if reached. These counts do not predict runtime frequency.",
    ]
    providers = Counter(r["resolution"] for r in report["providers"])
    lines += [
        "",
        f"The runtime qualifies **{providers['runtime']}** dependencies and the loader maps **{providers['guest']}** guest libraries. "
        f"Of {t['import_slots']:,} import slots, {t['eager']:,} must bind at startup. "
        f"{t['unknown_deferred_names']} deferred identities have no verified library-specific name.",
    ]
    if report["unqualified_dependencies"]:
        lines.extend(["", "### Dependencies to investigate", ""])
        lines.extend("- " + md(x) for x in report["unqualified_dependencies"])
    if "native_tls_resolver_unverified" in report["blockers"]:
        lines += [
            "",
            "### Immediate blocker",
            "",
            "The loader found a thread-local storage module relocation and the runtime requires a verified TLS resolver. "
            "Resolving ordinary library names alone cannot clear this check.",
        ]
        for r in report["unresolved"]:
            if r["function"] == "__tls_get_addr":
                lines.append(f"The `__tls_get_addr` import is {r['status']} in `{md(r['importers'])}`.")
    lines += [
        "",
        "## Mapped images",
        "",
        "| Image | Import slots | Eager | Deferred | Terminal | TLS module relocations |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for r in report["images"]:
        lines.append(
            "| "
            + " | ".join(
                md(r[k])
                for k in ["image", "import_slots", "eager", "deferred", "terminal", "tls_module_relocations"]
            )
            + " |"
        )
    lines += [
        "",
        "Eager and lazy describe when a slot binds. Terminal describes the behavior of a bound handler, "
        "such as an exit or failure path. A terminal slot may also be eager.",
        "",
        "## Deferred imports by dependency",
        "",
        "| Dependency | Distinct imports | Slots | Examples |",
        "|---|---:|---:|---|",
    ]
    for r in report["providers"]:
        if r["deferred"]:
            labels = [
                i["function"]
                for i in report["unresolved"]
                if i["status"] == "deferred" and i["dependency"] == r["dependency"] and i["function"]
            ]
            lines.append(
                f"| {md(r['dependency'])} | {r['deferred_identities']} | {r['deferred']} | {', '.join('`' + md(label) + '`' for label in labels[:3])} |"
            )
    unknown = [r for r in report["unresolved"] if not r["function"] and r["status"] == "deferred"]
    if 0 < len(unknown) <= 24:
        lines += [
            "",
            "## Deferred imports without name matches",
            "",
            "| Library | NID | Importer |",
            "|---|---|---|",
        ]
        for r in unknown:
            lines.append(f"| {md(r['library'])} | `{md(r['nid'])}` | {md(r['importers'])} |")
    lines += [""] + extra_summary(report)
    if report["bundled_providers"]:
        lines += [
            "## Bundled provider decisions",
            "",
            "Each row belongs to one plan. Costs count the candidate’s imported symbol indices before deduplication.",
            "",
            "| Plan | Importer | Candidate | Decision | Reason | Imports | Eager |",
            "|---|---|---|---|---|---:|---:|",
        ]
        for r in report["bundled_providers"]:
            lines.append("| " + " | ".join(md(r[k]) for k in BUNDLED) + " |")
        lines.append("")
    lines += [
        "## Reading the exports",
        "",
        "- dependencies.csv gives the chosen provider for each importing image. A runtime provider can satisfy a dependency without a corresponding file on disk.",
        "- providers.csv summarizes the dependency requests. Import identities include module, library, identifier, kind, ABI and version fields.",
        "- unresolved_imports.csv groups deferred and failed imports while retaining importer counts. Blank names mean no unambiguous match in the supplied name dictionaries.",
        "- imports.csv lists each import slot. The JSON contains the original NIDs. The CSV files escape formula-like cells for spreadsheet readers.",
        "- Startup counts cover only the selected application modules. Successful calls and gameplay require runtime evidence.",
        "",
    ]
    return "\n".join(lines)


def export(report, target):
    target.mkdir(mode=0o700, parents=True, exist_ok=False)
    (target / "report.json").write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    (target / "report.md").write_text(summary(report), encoding="utf-8")
    if not report["inventory_complete"]:
        return

    def cell(x):
        return "'" + x if isinstance(x, str) and x.lstrip().startswith(("+", "-", "@", "=")) else x

    tables = [
        ("dependencies", "dependencies", DEPS),
        (
            "providers",
            "providers",
            "dependency resolution importers import_slots eager deferred deferred_identities terminal rejected_imports".split(),
        ),
        (
            "unresolved_imports",
            "unresolved",
            ["status", "function", *IDENTITY, "slots", "eager_slots", "importers", "reason"],
        ),
        ("imports", "imports", [*FIELDS, "function"]),
        ("bundled_providers", "bundled_providers", BUNDLED),
        ("plugin_plans", "plugin_plans", PLUGINS),
        ("additional_imports", "additional_imports", OPTIONAL),
        ("additional_dependencies", "additional_dependencies", ["importer", "dependency", "candidate"]),
        ("references", "references", REFERENCES),
        ("lookups", "lookups", LOOKUP),
    ]
    outputs = [(name, report[label], fields) for name, label, fields in tables if label in report]
    if "lookup_evidence" in report:
        evidence = report["lookup_evidence"]
        outputs += [
            ("lookup_events", evidence["events"],
             "seq event thread importer offset op module handle symbol provider outcome result requirement fallback_for recovered_by".split()),
            ("lookup_observations", evidence["candidates"], LOOKUP + ["observation", "loads", "resolves"]),
        ]
    for name, rows, fields in outputs:
        with (target / (name + ".csv")).open("w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(fields)
            for row in rows:
                w.writerow(cell(row[k]) for k in fields)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("application", type=Path, help="Application root, its eboot.bin or a supported image")
    parser.add_argument(
        "--repo", type=Path, help="Trusted emulator checkout (default: current directory or script parent)"
    )
    parser.add_argument("--build", type=Path, help="Matching Release build directory (default: REPO/build)")
    parser.add_argument("--stubs", type=Path, help="Optional local ps5rs data/stubs/by_library directory")
    parser.add_argument(
        "--names", type=Path, help="Optional earlier imports.csv for verified library/NID labels"
    )
    parser.add_argument(
        "--all", action="store_true", help="Inspect additional application and support PRX files"
    )
    parser.add_argument(
        "--trace",
        action="store_true",
        help="Also scan local ELF call patterns and IL2CPP lookup descriptors (implies --all, requires Capstone 5)",
    )
    parser.add_argument(
        "--lookup-events", type=Path, help="Join one local PS5_IMPORT_REPORT=lookups log (implies --trace)"
    )
    parser.add_argument(
        "--lookup-policy", type=Path, help="Local JSON of verified requirements and fallback sequences"
    )
    parser.add_argument(
        "--out", type=Path, default=Path("import-report"), help="A new directory for the report"
    )
    parser.add_argument("--against", type=Path, help="Compare with a prior report.json or report directory")
    parser.add_argument("--fail-on-regression", action="store_true", help="Return 3 for new regressions")
    args = parser.parse_args()
    if args.fail_on_regression and not args.against:
        parser.error("--fail-on-regression requires --against")
    os.umask(0o077)
    baseline = read_report(args.against) if args.against else None
    source = args.application.expanduser()
    if args.against and (source.suffix == ".json" or (source / "report.json").is_file()):
        if any((args.all, args.trace, args.names, args.stubs, args.lookup_events, args.lookup_policy)):
            parser.error("Scan options cannot be used with a saved report")
        report = read_report(source)
        result = compare(baseline, report)
        output = args.out.expanduser()
        output.mkdir(mode=0o700, parents=True, exist_ok=False)
        data = json.dumps(result, indent=2)
        (output / "comparison.json").write_text(data + "\n", encoding="utf-8")
        (output / "comparison.md").write_text("\n".join(comparison_lines(result)), encoding="utf-8")
        print(data)
        if args.fail_on_regression and result["regressions"]:
            return 3
        return int(bool(report.get("lookup_evidence", {}).get("required_failures")))
    source = source.resolve(strict=True)
    if source.is_file() and source.name == "eboot.bin":
        source = source.parent
    folders = [args.repo] if args.repo else [Path.cwd(), Path(__file__).resolve().parent.parent]
    root = next(
        (
            d.expanduser().resolve()
            for d in folders
            if (d.expanduser() / "experiments/live/startup_inventory.hpp").is_file()
        ),
        None,
    )
    check(root is not None, "Use --repo to select the emulator checkout.")
    build = (args.build or root / "build").expanduser().resolve()
    output = args.out.expanduser()
    check(
        not output.exists() and not output.is_symlink(),
        "Choose a new output directory. Existing reports are preserved.",
    )
    if args.stubs:
        args.stubs = args.stubs.expanduser()
        check(args.stubs.is_dir(), "The --stubs directory does not exist.")
    if args.names:
        args.names = args.names.expanduser()
        check(args.names.is_file(), "The --names CSV does not exist.")
    if args.lookup_policy:
        check(args.lookup_events, "--lookup-policy needs --lookup-events")
        args.lookup_policy = args.lookup_policy.expanduser()
        check(args.lookup_policy.is_file(), "Missing lookup policy")
    if args.lookup_events:
        args.lookup_events = args.lookup_events.expanduser()
        check(args.lookup_events.is_file(), "Missing lookup event log")
        args.trace = True
    if args.trace:
        check(source.is_dir(), "--trace requires a single application directory with readable ELF files")
    include_all = args.all or args.trace
    control, rows = scoped(source, build, include_all)
    report = analyze(control, rows, root, args.stubs, args.names, include_all, source if args.trace else None)
    if args.lookup_events and report["inventory_complete"]:
        from import_lookups import correlate

        report["lookup_evidence"] = correlate(report["lookups"], args.lookup_events, args.lookup_policy)
    failures = report.get("lookup_evidence", {}).get("required_failures", [])
    # Optional descriptive fields never influence the actual loader decisions.
    if source.is_dir():
        try:
            meta_file = source / "sce_sys" / "param.json"
            if meta_file.is_file() and not meta_file.is_symlink() and meta_file.stat().st_size <= 1048576:
                meta = json.loads(meta_file.read_text(encoding="utf-8-sig"))
                if isinstance(meta, dict) and isinstance(meta.get("titleId"), str):
                    report["title_id"] = meta["titleId"][:64]
                strings = meta["localizedParameters"]
                title = strings[strings["defaultLanguage"]]["titleName"]
                if isinstance(title, str):
                    report["application"] = (
                        title[:128] + " " + str(meta.get("contentVersion", ""))[:32]
                    ).strip()
        except (OSError, ValueError, KeyError, TypeError):
            pass
    if (root / ".git").exists():
        try:
            report["checkout"] = run(["git", "-C", root, "rev-parse", "HEAD"]).strip()
        except (OSError, ValueError):
            pass
    if args.against:
        report["comparison"] = compare(baseline, report)
    export(report, output)
    print(
        json.dumps(
            dict(
                output=str(output),
                admission=control.get("admission"),
                blockers=report["blockers"],
                **report.get("totals", {}),
                **({"required_lookup_failures": len(failures)} if args.lookup_events else {}),
                **{k: report[k] for k in ("additional_totals", "scan_warnings", "comparison") if k in report},
            ),
            indent=2,
        )
    )
    if args.fail_on_regression and report["comparison"]["regressions"]:
        return 3
    return 0 if report["inventory_complete"] and not report.get("scan_warnings") and not failures else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, csv.Error, subprocess.TimeoutExpired) as e:
        sys.exit(f"Inspection failed: {e}")
