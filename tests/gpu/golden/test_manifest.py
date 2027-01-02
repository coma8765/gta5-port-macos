"""Exercise the public AW manifests and failure paths without game data or Metal."""

from collections import Counter
from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest

import check


class AnimalWell(unittest.TestCase):
    def setUp(self):
        self.frames, self.variants = check.baseline()

    def test_coverage(self):
        self.assertEqual({k: v["draws"] for k, v in self.frames.items()},
                         {"1": 94, "41": 95, "6511": 95, "7711": 6, "7713": 10})
        all_stages = set.union(*self.variants.values())
        full = set.union(*(self.variants[k] for k in check.FULL))
        self.assertEqual(len(all_stages), 36)
        self.assertEqual(len({v[1] for v in full}), 29)
        self.assertEqual(Counter(stage for stage, _ in {v[:2] for v in all_stages}),
                         {"vertex": 1, "fragment": 33})
        for seq, variants in self.variants.items():
            self.assertEqual({v[0] for v in variants}, {"vertex", "fragment"})
            if seq in check.FULL:
                self.assertGreater(len(set(self.frames[seq]["targets"].values())), 1)

    def test_only_pinned_inputs_are_staged(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp)
            spec = {"inputs": {"frame.ps5s": check.sha(b"input")}}
            (source / "frame.ps5s").write_bytes(b"input")
            (source / "pack").mkdir()
            (source / "export").mkdir()
            (source / check.PROOF).write_bytes(b"old")
            dest = source / "request"
            check.stage_inputs(source, dest, spec)
            self.assertEqual(list(dest.iterdir()), [dest / "frame.ps5s"])
            (source / "frame.ps5s").write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "input mismatch"):
                check.stage_inputs(source, source / "next", spec)

    def test_draw_contract(self):
        # Use manifest digests to exercise the comparison independently of the compiler.
        variants = self.variants["1"]
        vertex = next(v for v in variants if v[0] == "vertex")
        fragment = next(v for v in variants if v[0] == "fragment" and v[3])
        expected = {vertex, fragment}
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
        spec = {"draws": 1, "order": check.sha(json.dumps([row], separators=(",", ":")).encode())}
        pack = dict(draw_count=1, translated_pairs=1, draws=[draw])
        self.assertEqual(check.check_draws(pack, rdna, spec, expected), {7})
        with self.assertRaisesRegex(ValueError, "rdna mismatch"):
            check.check_draws(pack, {**rdna, 1: "0"*64}, spec, expected)
        for field, reason in (("module_sha256", "spirv mismatch"),
                              ("translated_spirv_sha256", "lowered_spirv mismatch"),
                              ("msl_sha256", "msl mismatch"), ("abi_sha256", "bindings mismatch"),
                              ("reflection_sha256", "reflection")):
            changed = deepcopy(pack)
            changed["draws"][0]["fragment"][field] = "0"*64
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, reason):
                check.check_draws(changed, rdna, spec, expected)
        with self.assertRaisesRegex(ValueError, "untranslated"):
            check.check_draws(dict(pack, translated_pairs=0), rdna, spec, expected)
        with self.assertRaisesRegex(ValueError, "missing stage"):
            check.check_draws(pack, rdna, spec, variants)
        draw["packet_word_offset"] += 1
        with self.assertRaisesRegex(ValueError, "draw context"):
            check.check_draws(pack, rdna, spec, expected)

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
