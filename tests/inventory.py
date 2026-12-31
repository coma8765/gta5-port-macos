"""Standalone synthetic native reports, with no source image or CPU dependency."""
import csv
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
from analyze_imports import names_for
from inventory import export, inventory, probe, sha256
from inventory_profile import BACKING, SERVICES, function, registry

DIGEST = "a" * 64
UNKNOWN = function("libc", "XXXXXXXXXXX")
VIDEO = function("libSceVideoOut", "Up36PTk687E")
EVIDENCE = dict(module="import_descriptor", version="import_descriptor", abi="e_ident",
                kind="JUMP_SLOT", identifier="dynsym")


def report(*rows, compact=False):
    doc = dict(schema_version=1, track="check", executed=False, blockers=["backend_unqualified"],
               bindings=[], required_identities=[], selected_providers=[], modules=[],
               startup_writes=[], deferred_calls=[], evidence_sets=[["provider"]])
    if compact:
        doc.update(diagnostics=[], provenance=[EVIDENCE], deferred_policy="stop_before_use")
    modules = {}
    for i, (key, address) in enumerate(rows):
        # Incompatible versions originate in different importing modules.
        importer = "test" + key.version
        image = modules.setdefault(importer, dict(name=importer, abi=key.abi,
                                                   relocation_counts={"7": 0}, dependency_requirements=[]))
        image["relocation_counts"]["7"] += 1
        deps = image["dependency_requirements"]
        if not any(dep["dependency"] == key.dependency for dep in deps):
            letter = chr(ord("A") + len(deps))
            mod, lib = map(int, key.version.split("/"))
            native = dict(module=key.module, library=key.library, suffix="#" + letter + "#" + letter,
                          module_bits=mod, library_bits=lib, bindings=[])
            deps.append(dict(dependency=key.dependency, runtime_provider="stateless", native_import=native))
        tag = next(d["native_import"] for d in deps if d["dependency"] == key.dependency)
        tag["bindings"].append(i)
        symbol = key.nid + tag["suffix"]
        identity = dict(module=key.dependency, abi=key.abi, version=key.version, kind=key.kind, identifier=symbol)
        doc["required_identities"].append(dict(identity, symbol_index=i + 1, evidence=0 if compact else EVIDENCE))
        row = dict(module=importer, type=7, target=0x1000 + i * 8, symbol=symbol, deferred=address is None,
                   value=address or 0, provider="runtime" if address else "", reason="" if address else "unresolved_symbol")
        if address:
            selected = len(doc["selected_providers"])
            doc["selected_providers"].append(dict(identity=identity, address=address, source="runtime"))
            doc["startup_writes"].append(i)
        else:
            selected = None
            doc["deferred_calls"].append(i)
            if not compact:
                row["policy"] = "stop_before_use"
        diag = dict(addend=0, required=i, selected=selected, missing_evidence=None if address else 0,
                    decision="bound" if address else "deferred")
        if compact:
            row["diagnostic"] = i
            doc["diagnostics"].append(diag)
        else:
            row.update(diag)
        doc["bindings"].append(row)
    doc["modules"] = list(modules.values())
    return doc


def scan(doc, **kwargs):
    return inventory(doc, "build", DIGEST, **kwargs)


class InventoryTest(unittest.TestCase):
    def test_compact_and_expanded(self):
        rows = [(VIDEO, 0x7000002a), (UNKNOWN, None), (UNKNOWN, None)]
        expanded = scan(report(*rows))
        compact = report(*rows, compact=True)
        self.assertEqual(expanded, scan(compact))
        for row, diag in zip(compact["bindings"], compact["diagnostics"]):
            row["addend"] = diag.pop("addend")
        self.assertEqual(expanded, scan(compact))
        self.assertEqual(expanded["totals"]["slots"], 3)
        self.assertEqual(expanded["totals"]["identities"], 2)
        video, other = expanded["registry"]
        self.assertEqual(video["name"], "sceVideoOutOpen")
        self.assertIsNone(other["name"])
        self.assertEqual(other["policy"], "diagnostic_stop")
        self.assertEqual([s["slot"] for s in other["slots"]], [0x1008, 0x1010])
        self.assertEqual(other["slots"][0]["symbol"], "XXXXXXXXXXX#B#B")

    def test_qualification(self):
        doc = report((VIDEO, None), (VIDEO._replace(version="257/2"), None),
                     (VIDEO._replace(dependency="libc.prx", module="libc", library="libc"), None))
        entries = scan(doc)["registry"]
        self.assertEqual(len(entries), 3)
        self.assertEqual([e["name"] for e in entries], ["sceVideoOutOpen", None, None])
        self.assertEqual(entries[1]["flags"], ["unmatched_version"])
        self.assertFalse(any(e["callable"] for e in entries))

    def test_reviewed_pad_label(self):
        pad = function("libScePad", "hv1luiJrqQM")
        entry, = scan(report((pad, None)))["registry"]
        labels = names_for(TOOLS.parent, None, None, {pad.library})
        self.assertEqual(labels.get((pad.library, pad.nid)), "scePadInit")
        self.assertEqual(entry["name"], "scePadInit")
        self.assertTrue((TOOLS.parent / entry["name_evidence"]).is_file())
        self.assertFalse(entry["callable"])

    def test_pinned_counts(self):
        rows = list(BACKING.items()) + [(key, desc["trap"]) for key, desc in SERVICES]
        rows.extend((function("libSceAgc", f"{i:011}"), None) for i in range(396))
        summary = scan(report(*rows), pinned=True)["totals"]
        self.assertEqual(summary, dict(slots=406, identities=406, deferred_slots=396,
                                      deferred_identities=396, callable_identities=8, diagnostic_identities=398,
                                      verified_returns=0, observed_calls=0))
        with self.assertRaises(ValueError):
            scan(report(*rows[:-1]), pinned=True)

    def test_conflicts(self):
        with self.assertRaisesRegex(ValueError, "conflicting providers"):
            scan(report((VIDEO, None), (VIDEO, 0x7000002a)))
        with self.assertRaisesRegex(ValueError, "trap collision"):
            scan(report((VIDEO, 0x70000028)))
        with self.assertRaisesRegex(ValueError, "unclassified"):
            scan(report((function("unknown", UNKNOWN.nid), None)))
        key, desc = SERVICES[0]
        for candidate in [SERVICES[0], (key, dict(desc, name="other")), (UNKNOWN, dict(desc, signature="")),
                          (UNKNOWN, dict(desc, trap=desc["trap"] + 1))]:
            with self.assertRaises(ValueError):
                registry(SERVICES + [candidate])

    def test_bad_report(self):
        for field, value in [("executed", True), ("dispatch_count", 1), ("deferred_calls", []),
                             ("deferred_policy", "return"), ("evidence_sets", [[]])]:
            with self.assertRaises(ValueError):
                scan(dict(report((UNKNOWN, None), compact=True), **{field: value}))
        for index in [-1, 1, False, None]:
            doc = report((UNKNOWN, None), compact=True)
            doc["bindings"][0]["diagnostic"] = index
            with self.assertRaises(ValueError):
                scan(doc)
        doc = report((VIDEO, 0x7000002a))
        doc["selected_providers"][0]["identity"]["version"] = "257/2"
        with self.assertRaisesRegex(ValueError, "version"):
            scan(doc)

    def test_observations(self):
        doc = report((VIDEO, 0x7000002a), (UNKNOWN, None))
        observed = dict(source_sha256=DIGEST, revision="build", profile="video_out",
                        dynamic=[dict(identity=UNKNOWN._asdict())],
                        calls=[dict(identity=VIDEO._asdict(), observed_calls=3, verified_returns=2)])
        data = scan(doc, observations=observed, previous=scan(doc))
        self.assertEqual(data["dynamic"], observed["dynamic"])
        change = data["changes"]["Driver and display"]
        self.assertEqual(change["observed_calls"], 3)
        self.assertEqual(change["verified_returns"], 2)
        self.assertEqual(change["callable_identities"], 0)
        observed["calls"][0]["identity"] = UNKNOWN._asdict()
        with self.assertRaises(ValueError):
            scan(doc, observations=observed)

    def test_source_change(self):
        with TemporaryDirectory() as tmp:
            source = Path(tmp) / "image"
            source.write_bytes(b"original")

            def alter_image(command, timeout):
                command[1].write_bytes(b"changed")
                return b"{}"

            with patch("subprocess.check_output", side_effect=alter_image):
                with self.assertRaisesRegex(ValueError, "source changed"):
                    probe(Path("probe"), source)

    def test_cli(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "report.json"
            source.write_text(json.dumps(report((UNKNOWN, None), (VIDEO, 0x7000002a))))
            digest = sha256(source)
            for target in ("a", "b"):
                subprocess.run([sys.executable, "-B", TOOLS / "inventory.py", "--report", source,
                                "--digest", digest, "--revision", "build", "--output", root / target],
                               check=True, stdout=subprocess.PIPE)
            self.assertEqual(sha256(source), digest)
            for name in ("inventory.json", "inventory.csv"):
                self.assertEqual((root / "a" / name).read_bytes(), (root / "b" / name).read_bytes())
            with (root / "a" / "inventory.csv").open() as stream:
                self.assertEqual([r["module"] for r in csv.DictReader(stream)], ["libSceVideoOut", "libc"])
            with self.assertRaises(ValueError):
                export({}, TOOLS / "private")


if __name__ == "__main__":
    unittest.main()
