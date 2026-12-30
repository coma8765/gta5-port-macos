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

from native_libraries import library

repo = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(repo / "tools"))
import analyze_imports as audit
import import_trace as trace


def run(build, fixture, root):
    app = root / "application"
    subprocess.run([fixture, app, "1"], check=True)

    def report(name, *options, expected=0):
        out = root / name
        args = [
            sys.executable,
            "-B",
            repo / "tools/analyze_imports.py",
            app / "eboot.bin",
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

    app = root / "tls"
    subprocess.run([fixture, app, "1", "tls"], check=True)
    tls = report("tls-report")
    assert tls["images"][0]["tls_module_relocations"] == 1
    assert tls["blockers"] == [] and tls["startup_probe"]["startup_issues"] == 0
    assert [r["nid"] for r in tls["unresolved"]] == ["BBBBBBBBBBB"]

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
