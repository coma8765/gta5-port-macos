"""Verify the pack, both stages and each linked library against its source frame."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile
from threading import Barrier, Event, get_ident
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import metal_pack
from metal_pack_verify import check_symbols, verify_pack
from metal_pack import (check_varyings, constant_storage_address_space, inline_precise_arithmetic,
                        prepare_stages, push_dwords, readonly_fragment_modules)


class CompilerTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.request = tuple(self.root / name for name in ("capture", "frame", "pack", "cache"))
        self.helper = self.root / "translate"
        for name in ("translate", "metal", "metallib", "spirv-val", "spirv-as", "spirv-dis"):
            (self.root / name).write_text(name)
        self.resources = self.root / "resources"
        self.resources.mkdir()
        (self.resources / "metal_stdlib").write_text("headers")

        def identify(tool, flag):
            return {"--revision": metal_pack.CROSS_REVISION, "--version": "1",
                    "-print-resource-dir": str(self.resources)}[flag]

        commands = patch("metal_pack.run", side_effect=identify)
        commands.start()
        self.addCleanup(commands.stop)
        self.worker = metal_pack.MetalCompiler(self.helper, self.root, self.root, jobs=2)

    def test_standalone_identity_rechecks_tools_and_resources(self):
        def identify(cached):
            return metal_pack._identify(*self.worker.tools, True, True, True, 2, cached)

        tools, namespace, resources = identify(True)
        self.assertEqual(resources, self.resources)
        self.assertTrue(self.worker.current())
        self.assertEqual(identify(False), (tools, None, None))
        (self.resources / "metal_stdlib").write_text("changed")
        self.assertFalse(self.worker.current())
        updated, new_namespace, _ = identify(True)
        self.assertEqual(updated, tools)
        self.assertNotEqual(new_namespace, namespace)
        self.helper.write_text("updated")
        updated, namespace, _ = identify(True)
        self.assertNotEqual(tools["translator_sha256"], updated["translator_sha256"])
        self.assertNotEqual(namespace, new_namespace)

    def test_headers_only_compile_standard_includes(self):
        directory = self.root / "private"
        with patch("metal_pack.run") as run:
            self.worker.prepare_headers(directory)
        source = directory / "headers.metal"
        self.assertEqual(source.read_text(), "#include <metal_stdlib>\n#include <simd/simd.h>\n")
        self.assertEqual(directory.stat().st_mode & 0o077, 0)
        self.assertEqual(self.worker.headers, (directory / "standard.pch").resolve())
        run.assert_called_once_with(self.root / "metal", f"-std={metal_pack.METAL_STANDARD}",
                                    "-fno-modules", "-x", "metal-header", source, "-o", directory / "standard.pch")
        with patch("metal_pack._pack") as build, patch("metal_pack_verify.verify_pack"):
            build.return_value = (0, SimpleNamespace(hits=0, misses=3))
            self.worker.build_verified(*self.request)
        self.assertEqual(build.call_args.kwargs["headers"], self.worker.headers)
        self.assertFalse(build.call_args.kwargs["single_use"])

    @patch("metal_pack_verify.verify_pack")
    @patch("metal_pack._pack")
    def test_header_failure_leaves_plain_compile_available(self, build, verify):
        with patch("metal_pack.run", side_effect=ValueError("precompile failed")):
            with self.assertRaisesRegex(ValueError, "precompile failed"):
                self.worker.prepare_headers(self.root / "private")
        build.return_value = (0, SimpleNamespace(hits=2, misses=3))
        self.assertEqual(self.worker.build_verified(*self.request), (2, 3))
        self.assertIsNone(build.call_args.kwargs["headers"])
        self.assertTrue(build.call_args.kwargs["single_use"])
        capture, frame, output, _ = self.request
        verify.assert_called_once_with(output, capture, frame, self.root / "metal-nm", self.root / "air-validate", 2,
                                       expected_toolchain=self.worker.identity.toolchain)

    @patch("metal_pack_verify.verify_pack")
    @patch("metal_pack._pack")
    def test_worker_rejects_incomplete_or_unverified_results(self, build, verify):
        build.return_value = (3, None)
        with self.assertRaisesRegex(ValueError, "incomplete_metal_pack"):
            self.worker.build_verified(*self.request)
        verify.assert_not_called()
        build.return_value = (0, SimpleNamespace(hits=0, misses=1))
        verify.side_effect = ValueError("invalid library")
        with self.assertRaisesRegex(ValueError, "invalid library"):
            self.worker.build_verified(*self.request)


class SchedulingTests(unittest.TestCase):
    def test_batched_symbols_are_checked_per_library(self):
        libraries = [Path("a:b c.metallib"), Path("d.metallib")]
        symbols = [f"{path}: 0000 T {entry}_main" for path in libraries for entry in ("vertex", "fragment")]
        check_symbols(libraries, "\n".join(symbols))
        # The union still contains both entries when one library is incomplete.
        with self.assertRaisesRegex(ValueError, "d.metallib"):
            check_symbols(libraries, "\n".join(symbols[:-1]))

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

        results = prepare_stages(draws, compile_stage, 2, lambda index, workers: index)
        self.assertEqual(results, [0, 1])
        self.assertCountEqual(seen, [("vertex", "a.spv"), ("fragment", "b.spv")])

    def test_ready_pair_links_while_unrelated_stage_runs_within_one_budget(self):
        def module(name):
            return {"module": name + ".spv", "module_sha256": name}

        draws = [{"vertex": module("shared"), "fragment": module(fragment)}
                 for fragment in ("slow", "fast", "last")]
        for jobs in (1, 2):
            with self.subTest(jobs=jobs):
                first = Event()
                linked = Event()
                workers_seen = set()
                order = []

                def translate(stage, source):
                    workers_seen.add(get_ident())
                    name = source["module_sha256"]
                    if name == "slow" and jobs > 1:
                        first.set()
                        self.assertTrue(linked.wait(timeout=5))
                    if name == "last":
                        self.assertTrue(linked.is_set())

                def link(index):
                    workers_seen.add(get_ident())
                    if index == 1:
                        if jobs > 1:
                            self.assertTrue(first.wait(timeout=5))
                        linked.set()
                    return index

                def prepare(index, pool):
                    order.append(index)
                    return pool.submit(link, index)

                results = prepare_stages(draws, translate, jobs, prepare)
                self.assertEqual([f.result() for f in results], [0, 1, 2])
                self.assertEqual(order[0], 1 if jobs > 1 else 0)
                self.assertEqual(len(workers_seen), jobs)

    def test_stage_worker_error_bubbles_up(self):
        def fail(stage, source):
            raise ValueError("translation failure")

        with self.assertRaisesRegex(ValueError, "translation failure"):
            prepare_stages([{"vertex": {"module": "a.spv", "module_sha256": "a"}}], fail, 2,
                           lambda *_: self.fail("invalid stage reached a pair"))


class AbiTests(unittest.TestCase):
    def test_array_shape_against_producer(self):
        row = dict(type="sampled_image", set=0, binding=69, count=1, shape="2d_array", sample_scalar="float")
        binding = dict(kind=4, set=0, binding=69, count=1, image_shape=2)
        abi = dict(resources=[row], push_constant=None, function_constant_indices=[])
        reflection = dict(bindings=[binding], push_constants=[], specialization=[])
        metal_pack.check_reflection("fragment", abi, reflection)
        for obj, key, value in ((row, "shape", "2d"), (row, "shape", "3d"), (row, "sample_scalar", "int"),
                                (binding, "image_shape", 1), (binding, "image_shape", True)):
            with self.subTest(key=key, value=value), patch.dict(obj, {key: value}):
                with self.assertRaisesRegex(ValueError, "descriptor_image_shape_disagrees_with_producer"):
                    metal_pack.check_reflection("fragment", abi, reflection)
        row["shape"] = "2d"
        binding["image_shape"] = 1
        metal_pack.check_reflection("fragment", abi, reflection)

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
