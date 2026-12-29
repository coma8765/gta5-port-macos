"""Read-only static checks for generated guests and the optional appendix image."""
from collections import Counter
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack

def require(condition, message):
    if not condition:
        raise ValueError(message)


def report(command, source, code=0):
    result = subprocess.run([sys.argv[1], command, source, "--json"], stdout=subprocess.PIPE,
                            timeout=30, check=False)
    require(result.returncode == code, f"{command} exit {result.returncode}")
    require(len(result.stdout) <= (16 << 20) + 1, "oversized report")
    doc = json.loads(result.stdout.decode("utf-8"))
    require(doc["schema_version"] == 1 and doc["executed"] is False, "static schema")
    return doc


def package_inspection(path):
    versions = dict(contentVersion="02.003.004", sdkVersion="0x0123456789abcDEF",
                    requiredSystemSoftwareVersion="0x1200000000000000")
    data = json.dumps(dict(versions, titleId="private")).encode()
    base, table, param = 300 << 20, 0x2100, 0x2200

    def probe(*, payload=data, flags=0, extra=0, offset=param, other=bytes(32),
              count=2, start=table, location=base, body_size=0x1000, expected=None,
              lih=False, total=base + 0x4000, length=0x3000, tail=base + 0x3000, end=0x1000):
        with path.open("wb") as f:
            if lih:
                f.write(struct.pack("<4s20xQ16x4Q", b"\x7fLIH", total, location, length, tail, end))
            else:
                f.write(b"\x7fFIH")
                f.seek(16)
                f.write(struct.pack("<QQ", 65536, base - 65536))
                f.seek(0x58)
                f.write(struct.pack("<Q", location))
            f.seek(base)
            f.write(struct.pack(">4s12xI4xI4xQQ", b"\x7fCNT", count, start, 0x2000, body_size))
            f.seek(base + table)
            entry = struct.pack(">6I8x", 0x2000, 0, flags, extra, offset, len(payload))
            f.write(entry + other)
            f.seek(base + param)
            f.write(payload)
            f.truncate(base + 0x4000)
        doc = report("inspect", path, 1)
        reason = "unsupported_lih_package" if lih else "unsupported_fih_package"
        require(doc["status"] == "fail" and doc["last_stage"] == "none"
                and doc["reason"] == reason, "package refusal changed")
        require(doc.get("package_versions") == expected and "private" not in str(doc)
                and "executable_sha256" not in doc, "unsafe package diagnostics")

    probe(expected=versions)
    require("package_versions" not in report("check", path, 1), "check read metadata")
    probe(lih=True, expected=versions)
    probe(lih=True, total=base + 0x4001)
    probe(lih=True, length=2**64 - 1)
    probe(lih=True, tail=base + 0x3001)
    probe(lih=True, end=0)
    probe(lih=True, length=0x20, tail=base + 0x20, end=0x3fe0)
    probe(lih=True, body_size=0x1001)  # Within the file, outside the CNT.
    probe(lih=True, flags=0x80000000)
    probe(flags=0x80000000)
    probe(extra=1)
    probe(other=struct.pack(">6I8x", 0x2000, 0, 0, 0, param, len(data)))
    probe(other=struct.pack(">6I8x", 1, 0, 0x80000000, 0, param - 1, 2))
    probe(count=0xffffffff)
    probe(start=0xfffffffe)
    probe(offset=table)
    probe(offset=0x2fff)
    probe(location=2**64 - 1)
    probe(body_size=2**64 - 1)
    probe(payload=data[:-1])
    probe(payload=data[:-1] + b',"sdkVersion":"0x0000000000000000"}')
    probe(payload=data.replace(b"02.003", b"02.0/3"))
    probe(payload=data.replace(b"0x12", b"0xyz"))


def check(source):
    info = report("inspect", source)
    require(info["status"] == "pass" and "modules" not in info, "inspect scope")
    doc = report("check", source)
    require(info["descriptor"] == doc["descriptor"], "descriptor changed")
    require(doc["status"] == "blocked" and doc["blockers"][-1] == "backend_unqualified"
            and doc["reason"] == doc["blockers"][0], "startup policy")
    require(doc["modules"][0]["name"] == doc["descriptor"]["entry"] == "eboot.bin", "entry")
    names = {m["name"] for m in doc["modules"]}
    require(all(b["module"] in names for b in doc["bindings"]), "unknown relocation owner")
    bindings = doc["bindings"]
    require(doc["startup_writes"] == [i for i, b in enumerate(bindings) if not b["deferred"]]
            and doc["deferred_calls"] == [i for i, b in enumerate(bindings) if b["deferred"]],
            "incomplete relocation partition")
    if "diagnostics" in doc:
        for identity in doc["required_identities"]:
            index = identity["evidence"]
            require(type(index) is int and 0 <= index < len(doc["provenance"]), "provenance index")
            identity["evidence"] = doc["provenance"][index]
    for b in bindings:
        if "diagnostics" in doc:
            if b["deferred"]:
                require("policy" not in b, "duplicate deferred policy")
                b["policy"] = doc["deferred_policy"]
            index = b["diagnostic"]
            require(type(index) is int and 0 <= index < len(doc["diagnostics"]), "diagnostic index")
            row = doc["diagnostics"][index]
            require(not row.keys() & b.keys(), "overlapping diagnostic")
            b.update(row)
        else:
            require("diagnostic" not in b, "missing diagnostics table")
        require(type(b["addend"]) is int and -(1 << 63) <= b["addend"] < (1 << 63), "signed addend")
        if b["deferred"]:
            require(b["policy"] == "stop_before_use" and b["type"] == 7
                    and b["decision"] == "deferred", "unsafe deferred call")
        else:
            require("policy" not in b, "deferred policy on eager write")
        if b["type"] == 8:
            require(b["decision"] == "relative" and b["required"] is None and b["selected"] is None
                    and b["missing_evidence"] is None, "relative identity")
        elif b["reason"] == "unresolved_symbol":
            identity = doc["required_identities"][b["required"]]
            require(identity["symbol_index"] > 0 and identity["evidence"]["identifier"] == "dynsym"
                    and identity["evidence"]["abi"] == "e_ident", "symbol provenance")
            require({k for k, v in identity["evidence"].items() if v is None}
                    == {k for k in identity["evidence"] if identity[k] is None}, "identity evidence")
            if b["deferred"]:
                require(identity["evidence"]["kind"] == "JUMP_SLOT", "callability evidence")
            require(identity["identifier"] == b["symbol"] and b["symbol"]
                    and b["selected"] is None and not b["provider"], "unresolved provider")
            unknown = {k for k in ("module", "abi", "version", "kind") if identity[k] is None}
            require(set(doc["evidence_sets"][b["missing_evidence"]]) == unknown | {"provider"}, "missing evidence")
    for module in doc["modules"]:
        counts = Counter(str(b["type"]) for b in doc["bindings"] if b["module"] == module["name"])
        require(dict(counts) == module["relocation_counts"], "incomplete bindings")
        require({c["dependency"] for c in module["candidates"]} == set(module["dependencies"]),
                "incomplete dependency decisions")
        require([d["dependency"] for d in module["dependency_requirements"]] == module["dependencies"],
                "incomplete dependency requirements")
        for dep in module["dependency_requirements"]:
            if dep["selected_module"] is None:
                require(dep["tls"] is None and dep["initializers"] is None, "guessed dependency state")
            else:
                mapped = next(m for m in doc["modules"] if m["name"] == dep["selected_module"])
                require(dep["tls"] == (mapped["tls"] is not None)
                        and dep["initializers"] == mapped["initializers"], "dependency startup state")
        for candidate in module["candidates"]:
            if candidate["selected"]:
                require(not candidate["reason"] and candidate["path"] in names, "unmapped selection")
            else:
                require(candidate["reason"], "unexplained rejection")
    return doc


def verify_image(source):
    digest = hashlib.sha256()
    with source.open("rb") as image:
        while chunk := image.read(1 << 20):
            digest.update(chunk)
    require(source.stat().st_size == 109838336 and digest.hexdigest() ==
            "17d74b91f326a9e84ceb98f1d71020940da658ae3e545663508fb701498cfce3", "appendix hash")


def appendix(source):
    verify_image(source)
    try:
        doc = check(source)
        app = doc["descriptor"]
        require((app["title_id"], app["version"], app["title"]) ==
                ("PPSA22520", "01.000.011", "ANIMAL WELL"), "appendix metadata")
        main = doc["modules"][0]
        fields = dict(entry_size=36264122, module_kind="self", wrapper_records=12,
                      elf_offset=0x1a0, elf_type=0xfe10, program_headers=14, entry=0x70,
                      relocation_counts={"1": 2, "6": 3, "7": 406, "8": 2812})
        for key, value in fields.items():
            require(main[key] == value, f"appendix {key}")
        require(len(main["segments"]) == 5 and len(main["dependencies"]) == 17, "appendix layout")
        require(all(d["selected_module"] is None and d["required_exports"] is None
                    for d in main["dependency_requirements"]), "unsupported dependency attribution")
        require(len(doc["modules"]) == 1 and not any(c["selected"] for c in main["candidates"]),
                "rejected dependency in graph")
        require(main["initializers"] == {"init": 16, "init_array": None, "init_array_size": 0},
                "main initializer metadata")
        groups = {d["dependency"]: d["unverified_tag_correlation"]["bindings"]
                  for d in main["dependency_requirements"]}
        require(sorted(i for group in groups.values() for i in group) ==
                [i for i, b in enumerate(doc["bindings"]) if b["type"] != 8], "suffix partition")
        require({dep: sum(i in doc["startup_writes"] for i in group)
                 for dep, group in groups.items() if set(group).intersection(doc["startup_writes"])}
                == {"libkernel.prx": 1, "libc.prx": 4}, "unexpected eager correlations")
        candidates = {c["path"]: c for c in main["candidates"]}
        require(Counter(c["reason"] for c in candidates.values()) == {
            "missing_dependency": 14, "unsupported_wrapper": 2, "unsupported_library_type": 1
        }, "candidate classification")
        require(doc["reason"] == "eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx",
                "first blocker")
        libc = candidates["sce_module/libc.prx"]
        observed = libc["observed_startup"]
        require(observed["tls"] and observed["initializers"]["init"] is not None and
                observed["unsupported_preinit"] and
                all(c["observed_startup"] is None for c in candidates.values() if c != libc),
                "rejected startup metadata")
        require(libc["soname"] == "libc.prx" and libc["exports"] == 2922 and
                libc["dependencies"] == ["libkernel.prx", "libSceLibcInternal.prx", "libSceSysmodule.prx"],
                "candidate inventory")
        require(Counter((b["reason"], b["deferred"]) for b in doc["bindings"]) == {
            ("", False): 2812, ("unresolved_symbol", False): 5, ("unresolved_symbol", True): 406
        }, "binding decisions")
        bindings = doc["bindings"]
        startup = [bindings[i] for i in doc["startup_writes"]]
        calls = [bindings[i] for i in doc["deferred_calls"]]
        require(Counter(b["decision"] for b in startup) == {"relative": 2812, "rejected": 5},
                "startup decisions")
        unresolved = [b for b in startup if b["decision"] == "rejected"]
        pair = [b for b in unresolved if b["type"] == 1]
        require(len({b["symbol"] for b in unresolved}) == 4 and len(pair) == 2
                and pair[0]["symbol"] == pair[1]["symbol"]
                and len({b["target"] for b in unresolved}) == 5, "distinct required writes")
        require(len(calls) == 406 and all(b["decision"] == "deferred" and b["type"] == 7
                and doc["required_identities"][b["required"]]["kind"] == "function" for b in calls), "deferred calls")
    finally:
        verify_image(source)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        package_inspection(Path(tmp) / "package")
    root = Path(sys.argv[2])
    expected = json.loads((Path(__file__).resolve().parents[2] / "tools/fixtures/expected.json").read_text())
    for name in ("A", "B"):
        doc = check(root / name)
        with tempfile.TemporaryDirectory() as scratch:
            image = Path(scratch) / "application.dat"
            image.write_bytes(pack(root / name, reverse=True))
            require(check(image) == doc, "image and directory plans differ")
        spec = expected[name]
        main = doc["modules"][0]
        require(doc["descriptor"]["test_nids"] == spec["calls"], "fixture metadata")
        require(doc["blockers"] == ["backend_unqualified"], "unexpected loader blocker")
        require(main["segments"] and all(main[k] == spec[k] for k in ("entry", "bias", "dependencies")),
                "fixture layout")
        require(doc["initialization"] == spec["dependencies"] + ["eboot.bin"], "initialization order")
        if name == "A":
            require(main["tls"] is None and not doc["bindings"], "unexpected TLS or relocation")
        else:
            require(main["tls"]["filesz"] == 4 and main["elf_offset"] == 256, "wrapper or TLS")
            library = doc["modules"][1]
            require(library["name"] == "libfixture.so" and main["candidates"][0]["selected"]
                    and any(e["name"] == "fixture_error" for e in library["exports"]), "library export")
            binding, = doc["bindings"]
            require(binding["type"] == 8 and binding["provider"] == "eboot.bin"
                    and not binding["reason"] and not binding["deferred"]
                    and binding["value"] == spec["bias"] + binding["addend"]
                    and binding["target"] >= spec["bias"] and binding["value"] == binding["target"] + 8,
                    "relative write")

    # Only the synthetic execution harness registers the read provider.
    doc = check(root / "C")
    require(doc["blockers"] == ["eboot.bin:unresolved_symbol:6:fixture_read", "backend_unqualified"]
            and not doc["selected_providers"], "fixture read leaked into static preflight")

    require(report("inspect", root / "absent", 1)["status"] == "fail", "missing input")
    if len(sys.argv) == 4:
        appendix(Path(sys.argv[3]))
