"""Verify the pack, both stages and each linked library against its source frame."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from threading import Barrier
import unittest

from frame_manifest import sha
from metal_pack import (check_varyings, constant_storage_address_space, inline_precise_arithmetic,
                        json_bytes, prepare_stages, push_dwords, readonly_fragment_modules)


class SchedulingTests(unittest.TestCase):
    def test_distinct_stages_overlap_and_duplicates_are_not_compiled_twice(self):
        draws = [{"vertex": {"module": "a.spv", "module_sha256": "a"},
                  "fragment": {"module": "b.spv", "module_sha256": "b"}},
                 {"vertex": {"module": "a.spv", "module_sha256": "a"},
                  "fragment": {"error": "missing"}}]
        started = Barrier(2)
        seen = []

        def compile_stage(stage, source):
            seen.append((stage, source["module"]))
            started.wait(timeout=5)

        prepare_stages(draws, compile_stage, 2)
        self.assertCountEqual(seen, [("vertex", "a.spv"), ("fragment", "b.spv")])

    def test_stage_worker_error_bubbles_up(self):
        def fail(stage, source):
            raise ValueError("translation failure")

        with self.assertRaisesRegex(ValueError, "translation failure"):
            prepare_stages([{"vertex": {"module": "a.spv", "module_sha256": "a"}}], fail, 2)


class AbiTests(unittest.TestCase):
    fields = {"variable": "pc", "member": "words", "struct_type": "Push", "dwords": 32}
    support = "struct Push { uint words[32]; };"

    def test_inline_precise_helper_keeps_contraction_disabled(self):
        source = ("template<typename T>\n"
                  "[[clang::optnone]] T spvFMul(T l, T r)\n{\n    return l * r;\n}\n"
                  "[[clang::optnone]] float unrelated(float x)\n{\n    return x;\n}\n")
        self.assertEqual(inline_precise_arithmetic(source),
                         source.replace("[[clang::optnone]] T spvFMul(T l, T r)\n{\n",
                                        "static inline __attribute__((always_inline)) T spvFMul(T l, T r)\n"
                                        "{\n#pragma clang fp contract(off)\n"))

    def test_constant_storage_only_rewrites_bound_storage_structs(self):
        msl = ("fragment float f(device _12* a [[buffer(1)]], device _13& b [[buffer(2)]]) {\n"
               "    device _12* buffers[] = {a};\n"
               "    return buffers[0]->v + b.v;\n}\n")
        abi = {"resources": [{"type": "storage_buffer", "metal_index": 1, "count": 1}]}
        self.assertEqual(constant_storage_address_space(msl, abi),
                         msl.replace("device _12*", "constant _12*"))

    def test_storage_type_shared_with_unknown_slot_stays_device(self):
        msl = "fragment float f(device _9* a [[buffer(3)]], device _9* b [[buffer(7)]])"
        abi = {"resources": [{"type": "storage_buffer", "metal_index": 3, "count": 1}]}
        self.assertEqual(constant_storage_address_space(msl, abi), msl)

    def test_constant_storage_requires_read_only_metadata_at_every_use(self):
        draws = [
            {"fragment": {"module_sha256": "read_only", "reflection": "read.json"}},
            {"fragment": {"module_sha256": "mixed", "reflection": "read.json"}},
            {"fragment": {"module_sha256": "mixed", "reflection": "write.json"}},
            {"fragment": {"module_sha256": "incomplete", "reflection": "read.json"}},
            {"fragment": {"module_sha256": "incomplete"}},
            {"fragment": {"module_sha256": "atomic", "reflection": "atomic.json"}},
        ]
        storage = {"kind": 1, "count": 1, "buffer_written": [False], "buffer_atomic": [False]}
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            (folder / "read.json").write_text(json.dumps({"bindings": [storage]}))
            (folder / "atomic.json").write_text(
                json.dumps({"bindings": [dict(storage, buffer_atomic=[True])]}))
            (folder / "write.json").write_text(
                json.dumps({"bindings": [dict(storage, buffer_written=[True])]}))
            self.assertEqual(readonly_fragment_modules({"draws": draws}, folder), {"read_only"})

    def test_constant_push_read(self):
        source = self.support + "void f(constant Push& pc) { uint x = pc.words[20u]; }"
        self.assertEqual(push_dwords(self.fields, source), [20])

    def test_unused_forwarded_push(self):
        source = self.support + "void f(constant Push& pc) {} void g(constant Push& pc) { f(pc); }"
        self.assertEqual(push_dwords(self.fields, source), [])

    def test_dynamic_or_aliased_push(self):
        for code in ("uint x = pc.words[index];", "const auto& alias = pc;", "pc.other(3);"):
            with self.subTest(code=code), self.assertRaises(ValueError):
                push_dwords(self.fields, self.support + "void f(constant Push& pc) {" + code + "}")

    def test_varying_requires_exact_shape(self):
        item = dict(location=0, scalar="float", width=32, components=4, flat=False, per_vertex=False)
        guest = dict(location=0, source_location=0, custom=False, flat=False, per_vertex=False)
        with self.assertRaisesRegex(ValueError, "incompatible_stage_varying_location_0"):
            check_varyings({"outputs": [item]}, {"inputs": [dict(item, components=3)]}, [guest])

    def test_extra_barycentrics_require_an_actual_producer(self):
        item = dict(location=0, scalar="float", width=32, components=4, flat=False, per_vertex=False)
        generated = dict(item, name="gl_BaryCoordKHR", components=3)
        with self.assertRaisesRegex(ValueError, "missing_emulated_barycentric_producer_location_0"):
            check_varyings({"outputs": [item]}, {"inputs": [generated]}, [])

    def test_interpolation_must_match_guest_parameter(self):
        item = dict(location=0, scalar="float", width=32, components=4, flat=False, per_vertex=False)
        guest = dict(location=0, source_location=0, custom=False, flat=True, per_vertex=False)
        with self.assertRaisesRegex(ValueError, "incompatible_guest_interpolation_location_0"):
            check_varyings({"outputs": [item]}, {"inputs": [item]}, [guest])


def verify_pack(directory, capture_path, frame_path, metal_nm, validator, jobs=4):
    if not __debug__:
        raise RuntimeError("metal_pack_verification_requires_assertions")
    capture_sha = sha(capture_path.read_bytes())
    frame_bytes = frame_path.read_bytes()
    frame = json.loads(frame_bytes)
    pack = json.loads((directory / "pack.json").read_bytes())
    frame_sha = sha(frame_bytes)
    assert frame["capture_sha256"] == pack["capture_sha256"] == capture_sha
    assert pack["source_frame_sha256"] == frame_sha
    assert pack["toolchain_sha256"] == sha(json_bytes(pack["toolchain"]))
    assert pack["bound"] is pack["rendered"] is pack["presented"] is False
    assert pack["draw_count"] == len(pack["draws"]) == len(frame["draws"])
    tested = set()
    stages = set()
    linked_count = 0
    for row, source in zip(pack["draws"], frame["draws"]):
        for name in ("ordinal", "packet_word_offset", "vertex_count", "first_vertex"):
            assert row[name] == source[name]
        assert row["source_status"] == source["status"]
        assert row["input_diagnostics"] == source["missing_or_unsupported_inputs"]
        if "barycentric_lowering" in row:
            rule = row["barycentric_lowering"]
            assert rule["vertex_start"] == source["first_vertex"]
            assert rule["vertex_count"] == source["vertex_count"]
            assert rule["kind"] == "perspective_triangle_list_basis"
            assert rule["interpolation"] == "center_perspective"
            if pack["toolchain"]["barycentric_lowering"] == "perspective_triangle_list_phase_v1":
                assert rule["basis_offset"] == source["first_vertex"] % 3
        stages.update(row.get("unlowered_stage_keys", []))
        for stage in ("vertex", "fragment"):
            result = row[stage]
            if "translation_key" in result:
                stages.add(result["translation_key"])
            if result["status"] != "translated":
                continue
            producer = source[stage]
            reflection = frame_path.parent / producer["reflection"]
            assert result["reflection_path"] == producer["reflection"]
            assert result["reflection_sha256"] == sha(reflection.read_bytes())
            assert result["module_sha256"] == producer["module_sha256"]
            assert result["request_sha256"] == producer["request_sha256"]
            assert result["guest_entry"] == producer["guest_entry"]
            for role in ("msl", "air", "abi"):
                assert result[f"{role}_sha256"] == sha((directory / result[f"{role}_path"]).read_bytes())
            assert result["binding_remap"] == json.loads((directory / result["abi_path"]).read_bytes())
            if "barycentric_lowering" in row:
                spv = (directory / result["translated_spirv_path"]).read_bytes()
                assert sha(spv) == result["translated_spirv_sha256"] != producer["module_sha256"]

        if "pair_id" not in source:
            assert row["status"] == "unavailable" and "metal_translation_manifest" not in row
            continue
        assert row["pair_id"] == source["pair_id"]
        assert row["metal_translation_manifest"] == source["metal_translation_manifest"]
        sidecar_bytes = (directory / row["metal_translation_manifest"]).read_bytes()
        assert sha(sidecar_bytes) == row["metal_translation_manifest_sha256"]
        sidecar = json.loads(sidecar_bytes)
        assert sidecar["source_frame_sha256"] == frame_sha and sidecar["capture_sha256"] == capture_sha
        assert sidecar["pair_id"] == row["pair_id"] and sidecar["toolchain_sha256"] == pack["toolchain_sha256"]
        assert sidecar["status"] == row["status"]
        assert sidecar.get("barycentric_lowering") == row.get("barycentric_lowering")
        if row["status"] == "unavailable":
            assert "reason" in sidecar and "artifact_path" not in sidecar
            continue

        linked_count += 1
        library = directory / sidecar["artifact_path"]
        digest = sha(library.read_bytes())
        assert digest == sidecar["artifact_sha256"]
        for stage in ("vertex", "fragment"):
            abi = sidecar[stage]
            assert abi["artifact_path"] == sidecar["artifact_path"] and abi["artifact_sha256"] == digest
            for role in ("entry_point", "binding_remap", "request_sha256", "module_sha256", "translation_key"):
                assert abi[role] == row[stage][role]
            for role in ("translated_spirv_path", "translated_spirv_sha256"):
                assert abi.get(role) == row[stage].get(role)
        tested.add(library)
    def check_library(library):
        symbols = subprocess.run([metal_nm, library], check=True, capture_output=True, text=True).stdout
        assert {"vertex_main", "fragment_main"} <= {line.split()[-1] for line in symbols.splitlines() if line}
        subprocess.run([validator, library], check=True)

    with ThreadPoolExecutor(max_workers=jobs) as workers:
        list(workers.map(check_library, sorted(tested)))
    assert len(stages) == pack["unique_stage_attempts"]
    assert len(tested) == pack["unique_linked_libraries"]
    assert linked_count == pack["translated_pairs"]
    print(f"verified {pack['draw_count']} rows, {linked_count} linked pairs and {len(tested)} Metal libraries")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pack", nargs="?", type=Path)
    parser.add_argument("capture", nargs="?", type=Path)
    parser.add_argument("frame", nargs="?", type=Path)
    parser.add_argument("--jobs", type=int, choices=range(1, 9), default=4)
    parser.add_argument("--metal-nm", type=Path)
    parser.add_argument("--air-validate", type=Path)
    args = parser.parse_args()
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(AbiTests)
    if not unittest.TextTestRunner().run(suite).wasSuccessful():
        return 1
    if args.pack is not None:
        if args.capture is None or args.frame is None:
            parser.error("pack verification requires CAPTURE and FRAME")
        if args.metal_nm is None or args.air_validate is None:
            metal = Path(subprocess.check_output(["xcrun", "--find", "metal"], text=True).strip())
            args.metal_nm = args.metal_nm or metal.with_name("metal-nm")
            args.air_validate = args.air_validate or metal.with_name("air-validate")
        verify_pack(args.pack, args.capture, args.frame, args.metal_nm, args.air_validate, args.jobs)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
