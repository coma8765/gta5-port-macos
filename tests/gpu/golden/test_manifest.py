"""Exercise shader file discovery and comparisons without captures or a device."""

from copy import deepcopy
import json
from pathlib import Path
import shutil
import tempfile
import unittest

from cases import HERE, load_cases, select
import check


class ShaderGoldens(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cases = load_cases()

    def test_coverage(self):
        # Keep the initial coverage floor while allowing new files to be added independently.
        full = select(self.cases, projected=False)
        projected = select(self.cases, projected=True)
        variants = {v for case in self.cases for v in case.variants}
        self.assertGreaterEqual(len(variants), 36)
        self.assertGreaterEqual(len({v.shader for v in variants}), 34)
        self.assertGreaterEqual(len({v.shader for case in full for v in case.variants}), 29)
        self.assertGreaterEqual(sum(case.draws for case in full), 284)
        self.assertGreaterEqual(sum(case.draws for case in projected), 16)
        self.assertGreaterEqual(sum(len(case.readback["targets"]) for case in full), 60)

    def test_focus_keeps_the_entire_capture(self):
        full = select(self.cases, projected=False)
        for shader in {v.shader for case in full for v in case.variants}:
            selected = select(self.cases, False, shader)
            self.assertEqual(selected, [case for case in full if shader in {v.shader for v in case.variants}])
        with self.assertRaisesRegex(ValueError, "no Metal captures"):
            select(self.cases, False, "absent")

    def test_same_sequence_in_independent_captures(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            case = self.cases[0]
            other = case._replace(inputs={**case.inputs, "frame.ps5s": check.sha(b"another capture")})
            self.assertEqual(case.source(root), other.source(root))
            (root / case.key).mkdir()
            (root / other.key).mkdir()
            self.assertNotEqual(case.source(root), other.source(root))

    def test_manifest_rejects_invalid_references(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            for name in ("frames", "shaders"):
                shutil.copytree(HERE / name, directory / name)
            case = select(self.cases, False)[0]
            path = directory / "frames" / (case.key + ".json")
            data = json.loads(path.read_bytes())
            refs = data["variants"]
            for reason, overrides in [
                ("duplicate references", dict(variants=refs + refs[:1])),
                ("unknown variants", dict(variants=refs + ["unknown/base"])),
                ("missing stage", dict(variants=[r for r in refs if r.startswith("vertex-")])),
                ("invalid replay inputs", dict(inputs={**data["inputs"], "../stale": check.sha(b"")})),
                ("invalid Metal expectations", dict(readback={**data["readback"], "width": 0})),
            ]:
                path.write_text(json.dumps({**data, **overrides}))
                with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                    load_cases(directory)
            path.write_text(json.dumps(data))
            name, tag = refs[0].split("/")
            shader = directory / "shaders" / (name + ".json")
            doc = json.loads(shader.read_bytes())
            doc["variants"]["extra"] = dict(doc["variants"][tag])
            shader.write_text(json.dumps(doc))
            with self.assertRaisesRegex(ValueError, "duplicate variant"):
                load_cases(directory)
            doc["variants"]["extra"]["bindings"] = check.sha(b"other binding")
            shader.write_text(json.dumps(doc))
            with self.assertRaisesRegex(ValueError, "unreferenced variants"):
                load_cases(directory)
            # A new variant can be referenced without changing a central registry.
            data["variants"].append(name + "/extra")
            path.write_text(json.dumps(data))
            extended = next(c for c in load_cases(directory) if c.key == case.key)
            self.assertEqual(len(extended.variants), len(case.variants) + 1)

    def test_output_dimensions_come_from_the_capture(self):
        data = bytes(range(24))
        expected = dict(width=3, height=2, rgba=check.sha(data))
        flip = dict(width=3, height=2, row_bytes=12)
        check.check_rgba(flip, data, expected)
        for change, pixels in [({"width": 2, "height": 3}, data), ({"row_bytes": 16}, data),
                               ({}, data[::-1]), ({}, data[:-1])]:
            with self.assertRaisesRegex(ValueError, "final RGBA"):
                check.check_rgba({**flip, **change}, pixels, expected)

    def test_only_pinned_inputs_are_staged(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp)
            inputs = {"frame.ps5s": check.sha(b"input")}
            (source / "frame.ps5s").write_bytes(b"input")
            (source / "pack").mkdir()
            (source / "export").mkdir()
            (source / check.PROOF).write_bytes(b"old")
            dest = source / "request"
            check.stage_inputs(source, dest, inputs)
            self.assertEqual(list(dest.iterdir()), [dest / "frame.ps5s"])
            (source / "frame.ps5s").write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "input mismatch"):
                check.stage_inputs(source, source / "next", inputs)

    def test_draw_contract(self):
        # Use manifest digests to exercise the comparison independently of the compiler.
        case = next(c for c in self.cases if any(v.stage == "fragment" and v.lowered_spirv
                                                 for v in c.variants))
        variants = case.variants
        vertex = next(v for v in variants if v.stage == "vertex")
        fragment = next(v for v in variants if v.stage == "fragment" and v.lowered_spirv)
        draw = dict(ordinal=1, status="translated", packet_word_offset=7, first_vertex=0, vertex_count=3)
        rdna = {}
        row = [7, 0, 3]
        for entry, key in enumerate((vertex, fragment)):
            stage, rdna[entry], module, lowered, msl, bindings = key
            reflection = check.sha(stage.encode())
            draw[stage] = dict(guest_entry=entry, status="translated", module_sha256=module,
                               msl_sha256=msl, abi_sha256=bindings, reflection_sha256=reflection)
            if lowered:
                draw[stage]["translated_spirv_sha256"] = lowered
            row.extend((*key, reflection))
        spec = case._replace(draws=1, variants=frozenset((vertex, fragment)),
                             order=check.sha(json.dumps([row], separators=(",", ":")).encode()))
        pack = dict(draw_count=1, translated_pairs=1, draws=[draw])
        self.assertEqual(check.check_draws(pack, rdna, spec), {7})
        with self.assertRaisesRegex(ValueError, "rdna mismatch"):
            check.check_draws(pack, {**rdna, 1: "0"*64}, spec)
        for field, reason in (("module_sha256", "spirv mismatch"),
                              ("translated_spirv_sha256", "lowered_spirv mismatch"),
                              ("msl_sha256", "msl mismatch"), ("abi_sha256", "bindings mismatch"),
                              ("reflection_sha256", "reflection")):
            changed = deepcopy(pack)
            changed["draws"][0]["fragment"][field] = "0"*64
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, reason):
                check.check_draws(changed, rdna, spec)
        with self.assertRaisesRegex(ValueError, "untranslated"):
            check.check_draws(dict(pack, translated_pairs=0), rdna, spec)
        with self.assertRaisesRegex(ValueError, "missing stage"):
            check.check_draws(pack, rdna, spec._replace(variants=variants))
        draw["packet_word_offset"] += 1
        with self.assertRaisesRegex(ValueError, "draw context"):
            check.check_draws(pack, rdna, spec)

    def test_readback_contract(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            data = b"target"
            targets = {"7": check.sha(data)}
            record = dict(writer="draw", writer_packet_word_offset=7, file="resource-0.bin",
                          bytes=len(data), sha256=targets["7"])
            path = directory / record["file"]
            path.write_bytes(data)
            check.check_targets(directory, [record], targets, {7})
            for records in ([], [record, record], [dict(record, writer="fill")],
                            [dict(record, writer_packet_word_offset=8)], [dict(record, bytes=1)]):
                with self.subTest(records=records), self.assertRaises(ValueError):
                    check.check_targets(directory, records, targets, {7})
            path.write_bytes(b"change")
            with self.assertRaisesRegex(ValueError, "readback mismatch"):
                check.check_targets(directory, [record], targets, {7})
            # A self-consistent receipt still needs to match the independent baseline.
            record["sha256"] = check.sha(path.read_bytes())
            with self.assertRaisesRegex(ValueError, "readback mismatch"):
                check.check_targets(directory, [record], targets, {7})


if __name__ == "__main__":
    unittest.main()
