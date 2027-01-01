"""Offline import reports from generated images and invented lookup descriptors."""

import csv
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from collections import defaultdict

from native_libraries import importer, library, plugin_with_support

repo = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(repo / "tools"))
import analyze_imports as audit
import import_trace as trace


def run(build, fixture, root):
    app = root / "application"
    subprocess.run([fixture, app, "1"], check=True)

    def report(name, *options, expected=0, source=None):
        out = root / name
        args = [
            sys.executable,
            "-B",
            repo / "tools/analyze_imports.py",
            source or app / "eboot.bin",
            "--build",
            build,
            "--out",
            out,
            *options,
        ]
        result = subprocess.run(args, capture_output=True, text=True)
        assert result.returncode == expected, (args, result.stdout, result.stderr)
        return json.loads((out / "report.json").read_text())

    first = report("startup")
    assert first["checked_against_project_probe"] and not first["executed"]
    assert first["totals"]["deferred_identities"] == 1
    assert "additional_totals" not in first
    assert report("startup", "--all", expected=1) == first  # No overwrite.

    plugins = app / "Media/Plugins"
    plugins.mkdir(parents=True)
    (plugins / "guest.prx").write_bytes(library())
    names = root / "names.csv"
    names.write_text("library,nid,function\nlibc,BBBBBBBBBBB,=example\n")
    args = ["--all", "--names", names]
    if importlib.util.find_spec("capstone"):
        args.append("--trace")
    full = report("expanded", *args)
    assert full["startup_probe"] == first["startup_probe"]
    assert full["totals"]["named_deferred_identities"] == 1
    assert full["totals"]["deferred_identities"] == first["totals"]["deferred_identities"]
    assert full["additional_images"] == ["Media/Plugins/guest.prx", "sce_module/libc.prx"]
    assert full["additional_imports"] and not full["scan_warnings"]
    assert full["unresolved"][0]["function"] == "=example"
    with (root / "expanded/unresolved_imports.csv").open() as file:
        assert next(csv.DictReader(file))["function"] == "'=example"
    if "--trace" in args:
        assert any(r["nid"] == "BBBBBBBBBBB" and r["sites"] == 1 for r in full["references"])
        assert full["lookups"] == []

    (plugins / "invalid.prx").write_bytes(b"invalid")
    fail = report("partial", "--all", expected=1)
    assert fail["inventory_complete"] and fail["totals"] == first["totals"]
    assert fail["scan_warnings"][0]["image"] == "Media/Plugins/invalid.prx"
    (app / "sce_module/libc.prx").unlink()
    missing = report("missing", expected=1)
    assert missing["missing_required_file"] == "sce_module/libc.prx"
    assert not missing["inventory_complete"] and "totals" not in missing

    app = root / "agc-multi"
    subprocess.run([fixture, app, "1", "agc-multi"], check=True)
    graphics = report("agc-report")
    assert not graphics["blockers"] and graphics["totals"]["deferred_identities"] == 1  # end marker
    for provider, ids in [
        ("libSceAgc", {"6nths4DHNrs", "AAeX-U5-P3M", "vieBRwlh1Lw"}),
        ("libSceAgcDriver", {"6UzEidRZwkg", "+T8Xo6LtFJI", "HF3YllT3mXU"}),
    ]:
        offers = [r for r in graphics["imports"] if r["nid"] in ids]
        assert {r["nid"] for r in offers} == ids and len(offers) == 3
        assert all(r["dependency"] == provider + ".prx" and r["module"] == r["library"] == provider
                   and r["provider"] == r["status"] == "runtime" for r in offers)

    app = root / "libc-detach"
    subprocess.run([fixture, app, "1", "libc-detach"], check=True)
    libc = report("libc-report")
    assert not libc["blockers"] and libc["totals"]["terminal"] == 2
    for nid, status in [("L7f7zYwBvZA", "runtime"), ("-QgqOT5u2Vk", "terminal"), ("W0j6vCxh9Pc", "terminal")]:
        row, = [r for r in libc["imports"] if r["nid"] == nid]
        assert row["provider"] == "runtime" and row["status"] == status
        assert row["dependency"] == "libc.prx" and row["module"] == row["library"] == "libc"

    app = root / "pathless-offline"
    subprocess.run([fixture, app, "1", app.name], check=True)
    offline = report("pathless-report")
    assert not offline["blockers"] and [r["nid"] for r in offline["unresolved"]] == ["BBBBBBBBBBB"]
    wrong_library = defaultdict(list)
    # AnyPS5 7251c7a8, libSceHttp and libSceNpSessionSignaling Export.cpp.
    for module, names in [
        ("libSceHttp", ("SendRequest", "GetStatusCode", "GetResponseContentLength", "GetAllResponseHeaders", "ReadData")),
        ("libSceNpSessionSignaling", ("CreateContext",)),
    ]:
        for name in names:
            nid = trace.nid("sce" + module.removeprefix("libSce") + name)
            row, = [r for r in offline["imports"] if r["nid"] == nid]
            assert row["dependency"] == module + ".prx" and row["module"] == row["library"] == module
            assert row["status"] == row["provider"] == "runtime" and row["kind"] == "function"
            assert (row["abi"], row["module_version"], row["library_version"]) == ("521", "257", "1")
            # Hold even the module and version constant. A different library
            # exporting the same NID must not mask a gap in either catalog.
            other = "libSceHttp2" if module == "libSceHttp" else "libSceNpSignaling"
            wrong_library["request"].append([row[k] for k in audit.REQUEST])
            wrong_library["offer"].append(["runtime", *audit.identity(dict(row, library=other))])
    unmatched = dict(imports=[], images=[])
    audit.optional(unmatched, wrong_library, repo, None, None, None)
    assert unmatched["additional_totals"]["application"]["new_unmatched"] == 6

    # A patch can supply both images while inheriting base-only metadata.
    # The individual layouts must keep their distinct failure diagnostics.
    pair = root / "paired"
    pair.mkdir()
    base = pair / "PPSA12345-app0"
    patch = pair / "PPSA12345-app0-patch0-union"
    subprocess.run([fixture, base, "1"], check=True)
    (base / "sce_sys/param.json").write_text('{"titleId":"PPSA12345","contentVersion":"01"}')
    for path in ("eboot.bin", "sce_module/libc.prx"):
        (base / path).write_bytes(struct.pack("<I28x", 0x1D3D154F))  # empty, invalid SELF
    app.rename(patch)
    (patch / "sce_sys/param.json").unlink()
    for source, reason in [(base, "self_header"), (patch, "missing_metadata")]:
        invalid = report("standalone-" + reason, source=source, expected=1)
        assert invalid["blockers"] == [reason] and not invalid["inventory_complete"] and "totals" not in invalid
    merged = report("merged", source=pair)
    assert not merged["blockers"] and merged["inventory_complete"]
    assert merged["imports"] == offline["imports"] and merged["totals"] == offline["totals"]

    app = root / "web-api"
    subprocess.run([fixture, app, "1"], check=True)
    web_providers(app, report)

    app = root / "tls"
    subprocess.run([fixture, app, "1", "tls"], check=True)
    tls = report("tls-report")
    assert tls["images"][0]["tls_module_relocations"] == 1
    assert tls["blockers"] == [] and tls["startup_probe"]["startup_issues"] == 0
    assert [r["nid"] for r in tls["unresolved"]] == ["BBBBBBBBBBB"]

    # The executable and outer PRX each need their own resolver import.
    # Placement is a separate check, even when every required import binds.
    outer, inner = "Media/Modules/outer.prx", "Media/Modules/inner.prx"
    resolver = "vNe1w4diLCs"

    def mappings():
        probe = json.loads(subprocess.check_output([build / "ps5_inventory_probe", "--mappings", app]))
        assert not probe["executed"] and not probe["prepared"] and probe["mappings"]["module_count"] == 3
        return probe

    for mode in ("dependencies", "entry-overlap"):
        app = root / mode
        subprocess.run([fixture, app, "1", mode], check=True)
        linked = report(mode + "-report")
        assert linked["inventory_complete"] and not linked["blockers"]
        assert {r["image"]: r["tls_module_relocations"] for r in linked["images"]} == {
            "eboot.bin": 1, outer: 1, inner: 0,
        }
        assert {(r["importer"], r["provider"]) for r in linked["imports"] if r["status"] == "guest"} == {
            ("eboot.bin", outer), (outer, inner),
        }
        slots = [r for r in linked["imports"] if r["nid"] == resolver]
        assert {r["importer"] for r in slots} == {"eboot.bin", outer}
        assert all(r["dependency"] == "libkernel.prx" and r["provider"] == r["status"] == "runtime" for r in slots)
        placement = mappings()
        if mode == "dependencies":
            comparisons(root, linked, report, app)
            assert placement["admission"] == "no_static_blocker"
            for profile in ("default", "extended_mappings"):
                layout = placement["mappings"][profile]
                assert not layout["truncated"] and layout["conflict_count"] == 0
        else:
            assert (placement["stage"], placement["reason"]) == ("mappings", "scoped_mapping_overlap")
        outer_file = app / outer
        image = outer_file.read_bytes()
        assert image.count(b"vNe1w4diLCs#D#D") == 1
        outer_file.write_bytes(image.replace(b"vNe1w4diLCs#D#D", b"NoResolverX#D#D"))
        missing = report(mode + "-missing-resolver")
        assert missing["inventory_complete"] and missing["blockers"] == ["native_tls_resolver_unverified"]
        assert {(r["importer"], r["nid"]) for r in missing["imports"] if r["status"] == "deferred"} == {
            ("eboot.bin", "BBBBBBBBBBB"), (outer, "NoResolverX"),
        }
        blocked = mappings()
        assert (blocked["stage"], blocked["reason"]) == ("typed_plan", "native_tls_resolver_unverified")
        assert blocked["mappings"] == placement["mappings"]

    app = root / "bundled"
    subprocess.run([fixture, app, "1", "plugin-bundled"], check=True)
    startup = report("bundled-startup")
    expanded = report("bundled-all", "--all")
    assert expanded["totals"] == startup["totals"] and "plugin_plans" not in startup
    assert [p for p in expanded["bundled_providers"] if p["root"] == "startup"] == startup["bundled_providers"]
    plugin, provider = "Media/Plugins/guest.prx", "sce_module/inner.prx"
    plan = next(p for p in expanded["plugin_plans"] if p["plugin"] == plugin)
    assert plan["decision"] == "planned" and plan["blocker_count"] == 0, plan
    with (root / "bundled-all/bundled_providers.csv").open() as file:
        choices = [r for r in csv.DictReader(file) if r["root"] == plugin]
    assert len(choices) == 1 and choices[0]["importer"] == plugin and choices[0]["path"] == provider
    assert (choices[0]["decision"], choices[0]["imports"], choices[0]["eager"]) == ("selected", "1", "0")

    # A valid PRX with a different module identity cannot satisfy this edge.
    (app / provider).write_bytes((app / "Media/Plugins/other.prx").read_bytes())
    denied = report("bundled-denied", "--all")
    assert denied["totals"] == startup["totals"] and denied["blockers"] == startup["blockers"]
    decision = next(p for p in denied["bundled_providers"] if p["root"] == plugin)
    assert decision["decision"] == "declined" and decision["reason"] == "module_mismatch", decision
    with (root / "bundled-denied/plugin_plans.csv").open() as file:
        blocked = next(r for r in csv.DictReader(file) if r["plugin"] == plugin)
    assert blocked["decision"] == "blocked" and provider in blocked["first_blocker"], blocked


def comparisons(root, linked, report, app):
    from copy import deepcopy
    from import_lookups import correlate

    baseline = root / "dependencies-report"
    strict = ["--against", baseline, "--fail-on-regression"]
    same = report("same", *strict)["comparison"]
    assert same["unchanged_gaps"] == 1 and not same["regressions"] and same["unavailable"]

    inner = app / "Media/Modules/inner.prx"
    data = inner.read_bytes()
    inner.unlink()
    missing = report("lost-guest", *strict, expected=3)["comparison"]
    assert {r["reason"] for r in missing["regressions"]} == {"guest_to_missing", "guest_to_deferred"}
    assert "guest_to_missing" in (root / "lost-guest/report.md").read_text()
    inner.write_bytes(data)

    def saved(name, current, expected=0, prior=linked, flags=("--fail-on-regression",)):
        old, new, out = root / "old.json", root / "new.json", root / name
        old.write_text(json.dumps(prior))
        new.write_text(json.dumps(current))
        result = subprocess.run([sys.executable, "-B", repo / "tools/analyze_imports.py",
                                 new, "--against", old, "--out", out, *flags], capture_output=True, text=True)
        assert result.returncode == expected, (name, result.stderr, result.stdout)
        assert "private-name" not in result.stdout + result.stderr
        if expected == 1 and not out.exists():
            assert "Inspection failed" in result.stderr and "Traceback" not in result.stderr
            return
        diff = json.loads((out / "comparison.json").read_text())
        assert json.loads(result.stdout) == diff and "private-name" not in (out / "comparison.md").read_text()
        return diff

    # Swap a gap between two importers of the same versioned resolver.
    before = deepcopy(linked)
    a, b = [r for r in before["imports"] if r["nid"] == "vNe1w4diLCs"]
    a.update(status="deferred", provider="")
    after = deepcopy(linked)
    a, b = [r for r in after["imports"] if r["nid"] == "vNe1w4diLCs"]
    b.update(status="deferred", provider="")
    for r in after["imports"]:
        r["function"] = "private-name"
    after["imports"].reverse()
    diff = saved("swap", after, 3, before)
    assert [r["reason"] for r in diff["regressions"]] == ["runtime_to_deferred"]
    assert saved("advisory", after, prior=before, flags=()) == diff
    for field in [*audit.IDENTITY, "symbol_index", "timing"]:
        other = deepcopy(after)
        target = next(r for r in other["imports"] if r == b)
        target[field] = {"kind": "data", "timing": "eager"}.get(field, target[field] + "2")
        assert audit.compare(after, other)["regressions"][0]["reason"] == "new_to_deferred"

    # A repeated relocation with the same index is still a separate slot.
    repeated = deepcopy(linked)
    repeated["imports"].append(dict(repeated["imports"][0]))
    repeated["totals"]["import_slots"] += 1
    lost = deepcopy(repeated)
    lost["imports"][-1].update(status="unresolved", provider="")
    assert saved("repeat", lost, 3, repeated)["regressions"][0]["reason"] == "runtime_to_unresolved"
    reordered = deepcopy(lost)
    reordered["imports"].reverse()
    assert not saved("reordered", reordered, 0, lost)["regressions"]

    changed = deepcopy(linked)
    guest = next(r for r in changed["imports"] if r["status"] == "guest")
    guest["provider"] = "private-name"
    assert saved("wrong-provider", changed, 3)["regressions"][0]["reason"] == "guest_to_incompatible_provider"
    guest.update(provider="runtime", status="runtime")
    assert saved("compatible", changed)["changes"][0]["reason"] == "qualified_provider_change"
    guest["status"] = "terminal"
    assert saved("terminal", changed, 3)["regressions"][0]["reason"] == "guest_to_terminal"

    invalid_slot = deepcopy(linked)
    del invalid_slot["imports"][0]["abi"]
    for i, invalid in enumerate([None, {}, invalid_slot, dict(linked, profile="other"), dict(linked, inventory_complete=False),
                                 dict(linked, imports=[{}]), dict(linked, lookup_evidence={}),
                                 json.loads((root / "agc-report/report.json").read_text())]):
        assert saved("invalid-" + str(i), linked, 1, invalid) is None

    other_title = dict(linked, title_id="different")
    assert saved("unrelated", other_title, 1, dict(linked, title_id="original")) is None
    bad = root / "private-name.json"
    bad.write_text("{")
    for flags, status in [(["--against", bad], 1), (["--fail-on-regression"], 2)]:
        result = subprocess.run([sys.executable, "-B", repo / "tools/analyze_imports.py", baseline, *flags],
                                capture_output=True, text=True)
        assert result.returncode == status and "private-name" not in result.stderr

    def evidence(ok, fallback=False, truncated=False, required=True, module="private-name.prx"):
        policy = root / "policy.json"
        log = root / "events.log"
        rule = dict(importer="eboot.bin", module=module, symbol="private-name", required=required)
        if fallback or truncated:
            rule["fallback"] = ["other.prx"]
        policy.write_text(json.dumps([rule]))
        event = dict(importer="/app0/eboot.bin", module=module, symbol="private-name", op="resolve",
                     seq=1, event=1, thread=1, offset=1, handle=1, outcome="ok" if ok else "missing",
                     provider=module if ok else "", result=0 if ok else 2**31)
        events = [event]
        if fallback:
            events.append(dict(event, seq=2, event=2, module="other.prx", provider="other.prx", outcome="ok", result=0))
        if truncated:
            events.append(dict(truncated=True))
        log.write_text("".join("PLUGIN_LOOKUP " + json.dumps(e) + "\n" for e in events))
        return dict(linked, lookup_evidence=correlate([], log, policy))

    success = evidence(True)
    failure = evidence(False)
    assert saved("required", failure, 3, success)["regressions"][0]["reason"] == "required_lookup_failed"
    assert not saved("existing", failure, 1, failure)["regressions"]
    assert not saved("other-module", evidence(False, module="other.prx"), 1, success)["regressions"]
    assert saved("fallback", evidence(False, fallback=True), 0, success)["changes"][0]["reason"] == "confirmed_fallback"
    for i, unknown in enumerate([linked, evidence(False, required=False), evidence(False, truncated=True)]):
        diff = saved("unknown-" + str(i), unknown, 0, success)
        assert diff["unavailable"] and not diff["regressions"]


def web_providers(app, report):
    # One invented function represents the file-only Web API exports. The
    # other function already has a runtime implementation in the same module.
    web, symbol, runtime = "libSceNpCppWebApi", "WebApiValue", "iLnckwH2WBQ"
    entry = app / "eboot.bin"
    provider = f"sce_module/{web}.prx"
    plugin, support = "Media/Plugins/guest.prx", "sce_module/inner.prx"
    (app / plugin).parent.mkdir(parents=True)
    (app / plugin).write_bytes(plugin_with_support(web, symbol))
    (app / support).write_bytes(library(module="inner", export="AccessInner", dependency=web, request=symbol))
    (app / provider).write_bytes(library(module=web, export=symbol, dependency="libSceLibcInternal",
                                         request="InnerSymbol", eager=True))
    entry.write_bytes(importer(web, (symbol,), eager=True))
    eager = report("web-eager")
    assert eager["inventory_complete"] and "unresolved_symbol" in eager["blockers"]
    assert eager["totals"]["unresolved_eager_symbols"] == 1 and not eager["totals"]["deferred"]
    assert eager["unresolved"][0]["eager_slots"] == 1

    # Repeating the lazy import in the main image, an unloaded plugin and
    # a support library adds no further missing identities in the full scan.
    entry.write_bytes(importer(web, (symbol, symbol, runtime)))
    lazy = report("web-lazy", "--all")
    assert not lazy["executed"] and not lazy["blockers"] and not lazy["scan_warnings"]
    assert [i["image"] for i in lazy["images"]] == ["eboot.bin"]
    assert (lazy["totals"]["deferred"], lazy["totals"]["deferred_identities"]) == (2, 1)
    assert [(r["nid"], r["slots"]) for r in lazy["unresolved"]] == [(symbol, 2)]
    assert [(p["plugin"], p["decision"]) for p in lazy["plugin_plans"]] == [(plugin, "blocked")]
    choices = [p for p in lazy["bundled_providers"] if p["path"] == provider]
    assert {p["root"] for p in choices} == {"startup", plugin}
    for choice in choices:
        assert choice["decision"] == "declined" and choice["eager"] == 1
        assert choice["reason"] == f"{provider}:missing_dependency:sce_module/libSceLibcInternal.prx"
    repeat = [r for r in lazy["additional_imports"] if r["nid"] == symbol]
    assert {r["importer"] for r in repeat} == {plugin, support}
    assert all(r["resolution"] == "bundled_export" and r["bundled_matches"] == provider for r in repeat)
    counts = lazy["additional_totals"]["application"]
    assert counts["new_bundled"] == 1 and not counts["new_unmatched"]  # AccessInner only
    counts = lazy["additional_totals"]["support"]
    assert counts["new_unmatched"] == counts["new_unmatched_eager"] == 1 and not counts["new_bundled"]

    def offer(**options):
        return library(module=web, export=symbol, dependency="libkernel", request="6UgtwV+0zb4", **options)

    for reason, options in [("version_mismatch", dict(version=0x102)), ("symbol_kind_mismatch", dict(info=0x11))]:
        (app / provider).write_bytes(offer(**options))
        rejected = report("web-" + reason)
        choice, = rejected["bundled_providers"]
        assert choice["decision"] == "declined" and choice["reason"] == reason
        assert rejected["unresolved"] == lazy["unresolved"]

    (app / provider).write_bytes(offer())
    selected = report("web-selected", "--all")
    assert selected["inventory_complete"] and not selected["blockers"] and not selected["unresolved"]
    assert [(p["plugin"], p["decision"]) for p in selected["plugin_plans"]] == [(plugin, "planned")]
    assert {(p["root"], p["path"], p["decision"]) for p in selected["bundled_providers"]} == {
        ("startup", provider, "selected"), (plugin, support, "selected")}
    assert not selected["executed"] and {i["image"] for i in selected["images"]} == {"eboot.bin", provider}
    assert [(r["nid"], r["status"], r["provider"]) for r in selected["imports"] if r["importer"] == "eboot.bin"] == [
        (symbol, "guest", provider), (symbol, "guest", provider), (runtime, "runtime", "runtime")]

    # The loader declines a version-incompatible replacement. The imports
    # still request the original version, so both guest bindings are lost.
    (app / provider).write_bytes(offer(version=0x102))
    wrong = report("web-regression", "--against", app.parent / "web-selected/report.json",
                   "--fail-on-regression", expected=3)
    assert [r["reason"] for r in wrong["comparison"]["regressions"] if r["table"] == "imports"] == [
        "guest_to_deferred", "guest_to_deferred"]
    (app / provider).write_bytes(offer())
    (app / f"{web}.prx").write_bytes(offer())
    duplicate = report("web-duplicate", "--all")
    assert "ambiguous_dependency" in duplicate["blockers"]
    shared = [r for r in duplicate["additional_imports"] if r["nid"] == symbol]
    assert len(shared) == 2 and all(r["resolution"] == "ambiguous_file" for r in shared)


def grouping():
    # An exact file offer, a runtime match, a wrong version, a repeated
    # startup import and a duplicate across two plugins and a support PRX.
    tags = defaultdict(list)
    tags["candidate"] = [["a.prx"], ["b.prx"], ["sce_module/s.prx"]]
    base = ["s.prx", "s", "s", "AAAAAAAAAAA", "function", "521", "257", "1"]
    tags["offer"] = [["sce_module/s.prx", *base], ["runtime", *base[:3], "BBBBBBBBBBB", *base[4:]]]
    for index, (image, code, version) in enumerate(
        [
            ("a.prx", "A", "1"),
            ("b.prx", "B", "1"),
            ("a.prx", "A", "2"),
            ("b.prx", "A", "2"),
            ("sce_module/s.prx", "A", "2"),
            ("a.prx", "C", "1"),
            ("sce_module/s.prx", "D", "1"),
        ]
    ):
        tags["request"].append([image, *base[:3], code * 11, *base[4:7], version, str(index), "eager"])
    startup = dict(zip(audit.IDENTITY, base))
    startup["nid"] = "C" * 11
    out = dict(imports=[startup], images=[])
    audit.optional(out, tags, repo, None, None, None)
    assert [r["resolution"] for r in out["additional_imports"][:3]] == [
        "bundled_export",
        "catalog_match",
        "unmatched",
    ]
    assert out["additional_totals"]["application"]["new_unmatched"] == 1
    assert out["additional_totals"]["application"]["new_bundled"] == 1
    assert out["additional_totals"]["support"]["new_unmatched_eager"] == 1


def patterns():
    assert trace.nid("sceKernelDlsym") == "LwG8g3niqwA"
    code = b"\xe8\x00\x00\x00\x00\xff\x25\x05\x00\x00\x00"
    assert trace.transfers(code, 1000, {1016: "call"}) == {"call": 1}
    assert not trace.transfers(code[:-1], 1000, {1016: "call"})
    if not importlib.util.find_spec("capstone"):
        return
    import capstone

    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    decoder.detail = True
    code = (
        b"\x48\x8d\x05"
        + struct.pack("<i", 100 - 7)
        + b"\x48\x8d\x0d"
        + struct.pack("<i", 150 - 14)
        + bytes.fromhex(
            "48 89 45 c0 48 c7 45 c8 04 00 00 00 "
            "48 89 4d d0 48 c7 45 d8 03 00 00 00 "
            "c6 45 ec 00 e8 01 00 00 00"
        )
    )
    strings = {100: "demo", 150: "foo"}
    assert list(trace.lookups(code, 0, strings.get, decoder)) == [("demo", "foo")]
    strings[100] = "wrong_length"
    assert not list(trace.lookups(code, 0, strings.get, decoder))


if __name__ == "__main__":
    grouping()
    patterns()
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(sys.argv[1]), Path(sys.argv[2]), Path(tmp))
