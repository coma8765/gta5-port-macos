import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import indexed_export_worker as worker
import indexed_pack


class IndexedPack(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.capture = self.root / "saved ; capture.ps5s"
        self.capture_data = b"generated capture"
        self.capture.write_bytes(self.capture_data)
        self.output = self.root / "new pack"
        self.sha = hashlib.sha256(self.capture.read_bytes()).hexdigest()
        tool = str(Path(sys.executable).absolute())
        self.argv = [str(self.capture), str(self.output), "--sha256", self.sha, "--count", "2",
                     "--first-draw", tool, "--spirv-val", tool, "--translate-stage", tool]
        self.calls = []
        self.compilers = []
        self.ranges = None
        self.bad_draw = {}
        self.mesh = False
        self.fault = ""
        self.vertex_bindings = []
        self.vertex_resources = []
        self.fragment_bindings = []
        self.fragment_resources = []
        self.expect_array = False
        mock = patch.object(indexed_pack.subprocess, "run", side_effect=self.tool)
        self.addCleanup(mock.stop)
        mock.start()

    def stream(self):
        self.ranges = self.root / "saved ; ranges.bin"
        self.ranges.write_bytes(b"ranges\x00\xff")
        frame, ranges = self.capture.read_bytes(), self.ranges.read_bytes()
        self.sha = hashlib.sha256(b"PS5I1" + struct.pack("<Q", len(frame)) + frame +
                                  struct.pack("<Q", len(ranges)) + ranges).hexdigest()
        self.argv[self.argv.index("--sha256") + 1] = self.sha
        self.argv.extend(["--ranges", str(self.ranges)])

    def emit_member(self, cmd, cwd):
        if cmd[1] in ("--indexed-pair", "--indexed-stream-pair"):
            if self.ranges is None:
                _, flag, snapshot, ordinal, pair = cmd
                self.assertEqual(flag, "--indexed-pair")
            else:
                _, flag, snapshot, ranges, ordinal, pair = cmd
                self.assertEqual(flag, "--indexed-stream-pair")
                self.assertNotEqual(ranges, self.ranges)
                self.assertEqual(ranges.parent, cwd)
                self.assertEqual(ranges.stat().st_mode & 0o777, 0o400)
                self.assertEqual(ranges.read_bytes(), b"ranges\x00\xff")
                self.snapshots = {"frame": snapshot, "ranges": ranges}
            self.assertEqual(snapshot.parent, cwd)
            self.assertEqual(snapshot.stat().st_mode & 0o777, 0o400)
            self.assertNotEqual(snapshot, self.capture)
            self.assertEqual(snapshot.read_bytes(), self.capture_data)
            self.assertEqual(pair.name, "pair" + ordinal)
            self.calls.append(pair.name)
            pair.mkdir()
            for stage in ("mesh" if self.mesh and ordinal == "0" else "vertex", "fragment"):
                data = (stage + ordinal).encode()
                (pair / (stage + ".spv")).write_bytes(data)
                meta = dict(stage=stage, capture_sha256=self.sha, spirv_sha256=hashlib.sha256(data).hexdigest(),
                            draw=dict(index_count=3, packet_word_offset=100 + int(ordinal)))
                if stage == "vertex":
                    meta["bindings"] = self.vertex_bindings
                if stage == "fragment":
                    meta["bindings"] = self.fragment_bindings
                    meta.update(getattr(self, "fragment_activity", {}))
                if self.ranges is not None:
                    meta["draw"].update(segment_address=0x100000004, ordinal=int(ordinal))
                    meta["draw"].update(self.bad_draw)
                if self.fault == "capture":
                    meta["capture_sha256"] = "0" * 64
                if self.fault == "module":
                    meta["spirv_sha256"] = "0" * 64
                if self.fault == "draw" and stage == "fragment":
                    meta["draw"]["index_count"] = 4
                (pair / (stage + ".json")).write_text(json.dumps(meta))
        elif cmd[1] == "--indexed-stream-grid":
            _, _, snapshot, ranges, ordinal, grid = cmd
            self.assertEqual(snapshot.parent, cwd)
            self.assertEqual(ranges.parent, cwd)
            self.assertEqual(grid.name, "grid" + ordinal)
            grid.mkdir()
            data = ("compute" + ordinal).encode()
            (grid / "compute.spv").write_bytes(data)
            dispatch = dict(segment_address=0x100000004, packet_word_offset=5,
                            ordinal=int(ordinal), groups=[4, 4, 4], local=[8, 8, 1])
            dispatch.update(buffer_active=[], original_descriptors=[])
            dispatch.update(getattr(self, "bad_grid", {}))
            module = dict(stage="compute", dispatch=dispatch, bindings=[], capture_sha256=self.sha,
                          spirv_sha256=hashlib.sha256(data).hexdigest())
            if self.fault in ("capture_sha256", "spirv_sha256"):
                module[self.fault] = "0" * 64
            (grid / "compute.json").write_text(json.dumps(module))

    def tool(self, cmd, *, cwd, env, stdin, check):
        self.assertTrue(check)
        self.assertEqual(stdin, subprocess.DEVNULL)
        self.assertEqual(env["ANYPS5_NO_SHADER_CACHE"], "1")
        self.assertEqual(cwd.stat().st_mode & 0o777, 0o700)
        self.assertFalse(self.output.exists())
        if cmd[1] == "--indexed-stream-batch":
            tool, flag, snapshot, ranges, draws, grids, target = cmd
            self.compilers.append(flag)
            self.assertEqual(tool, Path(self.argv[self.argv.index("--first-draw") + 1]))
            self.assertEqual((draws, grids), ("2", "1"))
            self.assertEqual(target.parent, cwd)
            self.assertFalse(target.exists())
            target.mkdir()
            for role, count in (("pair", draws), ("grid", grids)):
                for i in range(int(count)):
                    member = target / f"{role}{i}"
                    if self.fault == "missing_member" and role == "grid":
                        continue
                    self.emit_member((tool, "--indexed-stream-" + role, snapshot, ranges,
                                      str(i), member), cwd)
            if self.fault == "extra_member":
                (target / "pair2").mkdir()
            if self.fault == "linked_member":
                grid = target / "grid0"
                grid.symlink_to(grid.rename(cwd / "other"), target_is_directory=True)
        elif cmd[1] in ("--indexed-pair", "--indexed-stream-pair", "--indexed-stream-grid"):
            self.compilers.append(cmd[1])
            self.emit_member(cmd, cwd)
        elif cmd[1] == "--target-env":
            _, _, target, spv = cmd
            self.assertEqual(target, "vulkan1.2" if self.mesh and spv.parent.name == "pair0" else "vulkan1.1")
            self.calls.append("validate " + spv.stem)
            if self.fault == "validate" and spv.parent.name == "pair1":
                raise subprocess.CalledProcessError(1, cmd)
        else:
            _, spv, stage, metal, abi, *flags = cmd
            self.calls.append("translate " + stage)
            if stage == "compute":
                self.assertEqual(flags, [])
                metal.write_text(stage)
                abi.write_text(json.dumps(dict(entry_point="compute_main", resources=[],
                                               local=[] if self.fault == "local" else [32, 1, 1])))
                return
            extra = ["--simd32-vertex"] if stage == "vertex" else []
            if stage == "vertex" and any(b["binding"] == 4 for b in self.vertex_bindings):
                extra.append("--indexed-array-image")
            if stage == "fragment" and self.expect_array:
                extra.append("--indexed-array-image")
            self.assertEqual(flags, ["--inline-precise"] if stage == "mesh" else
                             ["--inline-precise", "--scalar-regions"] + extra)
            self.assertEqual(spv.stem, stage)
            if self.fault == "translate" and spv.parent.name == "pair1":
                raise subprocess.CalledProcessError(2, cmd)
            if self.fault == "extra":
                (spv.parent / "extra").touch()
            if self.fault == "link":
                metal.symlink_to(self.capture)
            elif self.fault != "missing":
                metal.write_text(stage)
            resources = self.fragment_resources if stage == "fragment" else self.vertex_resources if stage == "vertex" else []
            info = dict(entry_point=stage + "_main", resources=resources)
            if stage == "mesh":
                info.update(local=[128, 1, 1], output_vertices=90, output_primitives=30,
                            output_topology="triangle", writes_layer=True)
                info.update(getattr(self, "bad_mesh", {}))
            abi.write_text(json.dumps(info))
            if self.fault in ("frame", "ranges") and spv.parent.name == "pair1" and stage == "fragment":
                path = self.snapshots[self.fault]
                path.chmod(0o600)
                path.write_bytes(bytes(path.stat().st_size))

    def cached_batch(self):
        self.stream()
        tool = Path(sys.executable).absolute()
        return SimpleNamespace(capture=self.capture, ranges=self.ranges, sha256=self.sha,
                               count=2, grid_count=1, output=self.output,
                               first_draw=tool, spirv_val=tool, translate_stage=tool,
                               batch_stream=True, translations=indexed_pack.TranslationCache())

    def test_private_worker_restart(self):
        self.stream()
        cache = self.root / "translations"
        cache.mkdir(mode=0o700)
        translator = self.root / "translator"
        translator.write_bytes(b"A")
        translator.chmod(0o700)

        def export(name):
            self.calls.clear()
            self.capture_data = name.encode()
            self.capture.write_bytes(self.capture_data)
            self.sha = indexed_pack.capture_digest(self.capture, self.ranges)
            requests = self.root / name
            requests.mkdir(mode=0o700)
            request = requests / self.sha
            request.mkdir(mode=0o700)
            for path, content in (("frame.ps5s", self.capture_data), ("ranges.bin", self.ranges.read_bytes()),
                                  ("request.ready", b"2 1\n")):
                (request / path).write_bytes(content)
                (request / path).chmod(0o600)
            self.output = self.root / self.sha
            with patch.dict(os.environ, PS5_INDEXED_TRANSLATION_KEY="11"*32):
                worker.main(["--requests", str(requests), "--store", str(self.root),
                             "--first-draw", sys.executable, "--translate-stage", str(translator),
                             "--spirv-val", sys.executable, "--batch-stream", "--translation-cache", str(cache)])
                self.assertNotIn("PS5_INDEXED_TRANSLATION_KEY", os.environ)
            self.assertTrue((request / "export.ready").is_file())
            self.assertEqual((self.output / "pair0/vertex.metal").read_text(), "vertex")

        export("first")
        self.assertEqual(self.calls.count("translate vertex"), 2)
        archive = cache / "translations.v1"
        self.assertEqual(archive.stat().st_mode & 0o777, 0o600)
        export("second")
        self.assertEqual(self.compilers, ["--indexed-stream-batch"] * 2)
        self.assertFalse(any(c.startswith(("validate ", "translate ")) for c in self.calls))
        translator.write_bytes(b"B")
        export("third")
        self.assertEqual(self.calls.count("translate vertex"), 2)
        prior = archive.read_bytes()
        self.fault = "capture_sha256"
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            export("bad")
        self.assertEqual(archive.read_bytes(), prior)
        self.assertFalse(self.output.exists())

    def test_worker_reuses_only_translations(self):
        args = self.cached_batch()
        indexed_pack.pack(args)
        self.assertEqual(sum(c.startswith("translate ") for c in self.calls), 5)
        (self.output / "pair0/vertex.metal").write_text("changed after publication")
        self.calls.clear()
        self.capture_data = b"next capture"
        self.capture.write_bytes(self.capture_data)
        args.sha256 = self.sha = indexed_pack.capture_digest(self.capture, self.ranges)
        args.output = self.output = self.root / "new capture"
        indexed_pack.pack(args)
        self.assertEqual(self.compilers, ["--indexed-stream-batch"] * 2)
        self.assertFalse(any(c.startswith(("validate ", "translate ")) for c in self.calls))
        self.assertEqual((self.output / "pair0/vertex.metal").read_text(), "vertex")
        for name, stage in (("pair0", "vertex"), ("pair1", "fragment"), ("grid0", "compute")):
            folder = self.output / name
            meta = json.loads((folder / (stage+".json")).read_bytes())
            self.assertEqual(meta["capture_sha256"], self.sha)
            for path, sha in json.loads((folder / "manifest.json").read_bytes()).items():
                self.assertEqual(indexed_pack.digest(folder / path), sha)

        args.output = self.output = self.root / "invalid"
        for self.fault in ("capture", "module", "draw", "spirv_sha256"):
            with self.assertRaises(ValueError):
                indexed_pack.pack(args)
            self.assertFalse(self.output.exists())
        self.fault = ""
        self.bad_grid = dict(buffer_active=[1])
        with self.assertRaisesRegex(ValueError, "invalid grid activity"):
            indexed_pack.pack(args)
        self.assertFalse(self.output.exists())

    def test_failed_pair_not_cached_and_hit_rechecks_reflection(self):
        args = self.cached_batch()
        self.vertex_array()
        self.vertex_resources[0]["count"] = 1
        with self.assertRaises(ValueError):
            indexed_pack.pack(args)
        self.assertFalse(self.output.exists())
        self.vertex_array()
        self.calls.clear()
        indexed_pack.pack(args)
        self.assertEqual(self.calls.count("translate vertex"), 2)
        # Still an array, hence identical translation flags, but the new
        # guest layout no longer agrees with the cached Metal reflection.
        self.calls.clear()
        args.output = self.output = self.root / "mismatched reflection"
        self.vertex_bindings[0].update(count=1, image_samplers=[0],
                                       guest_descriptor=self.vertex_bindings[0]["guest_descriptor"][:8])
        with self.assertRaisesRegex(ValueError, "ABI mismatch"):
            indexed_pack.pack(args)
        self.assertNotIn("translate vertex", self.calls)
        self.assertFalse(self.output.exists())

    def test_worker_tool_change_during_export(self):
        args = self.cached_batch()
        args.translate_stage = self.root / "translator"
        args.translate_stage.write_bytes(b"tool A")
        args.translate_stage.chmod(0o700)
        build_grid = indexed_pack.build_grid

        def replace_tool(*params):
            build_grid(*params)
            args.translate_stage.write_bytes(b"tool B")

        with patch.object(indexed_pack, "build_grid", replace_tool):
            with self.assertRaisesRegex(ValueError, "translation tools changed"):
                indexed_pack.pack(args)
        self.assertFalse(self.output.exists())
        self.calls.clear()
        args.translate_stage.write_bytes(b"tool A")
        indexed_pack.pack(args)
        self.assertEqual(sum(c.startswith("translate ") for c in self.calls), 5)

    def test_worker_translation_identity(self):
        args = self.cached_batch()
        args.translate_stage = self.root / "translator"
        args.translate_stage.write_bytes(b"tool A")
        args.translate_stage.chmod(0o700)
        indexed_pack.pack(args)
        self.calls.clear()
        args.output = self.output = self.root / "replacement"
        args.translate_stage.write_bytes(b"tool B")
        indexed_pack.pack(args)
        self.assertEqual(sum(c.startswith("translate ") for c in self.calls), 5)
        self.calls.clear()
        args.output = self.output = self.root / "mixed mesh"
        self.mesh = True
        indexed_pack.pack(args)
        # Same fragment SPIR-V, different Vulkan target for pair0.
        self.assertEqual(self.calls.count("validate fragment"), 1)
        self.assertEqual(self.calls.count("translate fragment"), 1)
        self.calls.clear()
        args.output = self.output = self.root / "array"
        self.mesh = False
        self.vertex_array()
        indexed_pack.pack(args)
        self.assertEqual(self.calls.count("translate vertex"), 2)
        self.assertNotIn("translate fragment", self.calls)

    def test_worker_cache_budgets(self):
        metal, abi = self.root / "test.metal", self.root / "test.abi.json"
        for count, size in [(2, 100), (100, 4)]:
            cache = indexed_pack.TranslationCache(count, size)
            def put(key, data=b"x"):
                metal.write_bytes(data)
                abi.write_bytes(b"a")
                cache.remember(key, metal, abi)
                metal.unlink()
                abi.unlink()
            put("a")
            put("b")
            self.assertTrue(cache.restore("a", metal, abi))
            put("c")
            self.assertFalse(cache.restore("b", metal, abi))
            put("too large", bytes(size))
            self.assertFalse(cache.restore("too large", metal, abi))
            self.assertTrue(cache.restore("a", metal, abi))
            with self.assertRaises(FileExistsError):
                cache.restore("c", metal, abi)

    def test_native_barycentric_link(self):
        port = dict(location=1, scalar="float", width=32, components=4, per_vertex=False, flat=False)
        param = dict(location=1, source_location=1, flat=False, per_vertex=False, custom=False)
        vs = dict(parameter_exports=[1])
        vertex = dict(outputs=[port])
        fs = dict(draw=dict(index_width=4), fragment_parameters=[param])
        fragment = dict(inputs=[port], native_barycentric=True)
        check = indexed_pack.check_native_link
        check(vs, vertex, fs, fragment)
        for v, va, f, fa in (
            (vs, vertex, fs, fragment | dict(native_barycentric=1)),
            (vs, vertex, fs | dict(draw=dict(index_width=0)), fragment),
            (vs, vertex, fs, fragment | dict(inputs=[port, port])),
            (vs, vertex, fs, fragment | dict(inputs=[port, port | dict(location=2)])),
            (vs, vertex, fs, fragment | dict(inputs=[port | dict(flat=True)])),
            (vs, dict(outputs=[port | dict(components=3)]), fs, fragment),
            (vs, dict(outputs=[]), fs, fragment),
            (dict(parameter_exports=[]), vertex, fs, fragment),
        ):
            with self.assertRaises(ValueError):
                check(v, va, f, fa)
        for change in (dict(per_vertex=True), dict(custom=True), dict(source_location=0)):
            with self.assertRaises(ValueError):
                check(vs, vertex, fs | dict(fragment_parameters=[param | change]), fragment)

    def vertex_array(self):
        self.vertex_bindings = [dict(set=0, binding=4, kind=4, role=1, count=2, image_shape=2,
                                     guest_descriptor=[1, 7 << 20, 0, 13 << 28, 0, 0, 0, 0] * 2,
                                     image_samplers=[0, 0])]
        self.vertex_resources = [dict(set=0, binding=4, type="sampled_image", count=2,
                                      shape="2d_array", sample_scalar="float", metal_index=0,
                                      needs_byte_size=False)]

    def test_vertex_array_fetch(self):
        self.stream()
        self.vertex_array()
        indexed_pack.main(self.argv)
        self.assertEqual(self.calls.count("translate vertex"), 2)

    def test_vertex_array_rejections(self):
        self.vertex_array()
        image = self.vertex_bindings[0]
        for change in (dict(binding=69), dict(image_shape=1), dict(image_samplers=[1, 0]),
                       dict(guest_descriptor=[0]*16), dict(guest_descriptor=[1]*16),
                       dict(count=True), dict(set=1)):
            with self.assertRaises(ValueError):
                indexed_pack.array_image("vertex", [image | change])
        for change in (dict(count=1), dict(metal_index=127), dict(sample_scalar="uint"),
                       dict(shape="2d"), dict(binding=69)):
            self.vertex_array()
            self.vertex_resources[0].update(change)
            self.failed(self.argv)
        self.vertex_resources = []
        self.failed(self.argv)

    def test_vertex_mixed_image_slots(self):
        self.vertex_array()
        self.vertex_bindings.append(dict(set=0, binding=3, kind=4, role=1, count=1, image_shape=1,
                                         guest_descriptor=[1, 7 << 20, 0, 9 << 28, 0, 0, 0, 0],
                                         image_samplers=[0]))
        self.vertex_resources.append(dict(set=0, binding=3, type="sampled_image", count=1,
                                          shape="2d", sample_scalar="float", metal_index=1,
                                          needs_byte_size=False))
        self.failed(self.argv)
        self.vertex_resources[-1]["metal_index"] = 2
        indexed_pack.main(self.argv)

    def test_vertex_sampled_pair(self):
        self.vertex_array()
        self.vertex_bindings[0]["image_samplers"] = [0, 1]
        self.vertex_bindings.append(dict(set=0, binding=57, count=1, kind=6, role=2,
                                         guest_descriptor=[1, 0, 0, 0], image_samplers=[]))
        self.vertex_resources.append(dict(set=0, binding=57, type="sampler", count=1,
                                          metal_index=0, needs_byte_size=False))
        indexed_pack.main(self.argv)

    def test_mesh_and_vertex_stream(self):
        self.stream()
        self.mesh = True
        indexed_pack.main(self.argv)
        for ordinal, stage in enumerate(("mesh", "vertex")):
            pair = self.output / f"pair{ordinal}"
            manifest = json.loads((pair / "manifest.json").read_text())
            self.assertEqual(set(manifest), {name.replace("vertex.", stage + ".")
                                             for name in indexed_pack.ARTIFACTS})

    def test_invalid_mesh_reflection(self):
        self.stream()
        self.mesh = True
        for fault in [dict(local=[0, 1, 1]), dict(output_primitives=257), dict(writes_layer=1)]:
            self.bad_mesh = fault
            with contextlib.redirect_stderr(io.StringIO()) as errors, self.assertRaises(SystemExit):
                indexed_pack.main(self.argv)
            self.assertIn("invalid mesh reflection", errors.getvalue())
            self.assertFalse(self.output.exists())

    def test_mixed_stream(self):
        self.stream()
        indexed_pack.main(self.argv + ["--grid-count", "2"])
        self.assertEqual({p.name for p in self.output.iterdir()}, {"grid0", "grid1", "pair0", "pair1"})
        for ordinal in range(2):
            grid = self.output / f"grid{ordinal}"
            manifest = json.loads((grid / "manifest.json").read_bytes())
            self.assertEqual(set(manifest), {"compute.json", "compute.spv", "compute.metal", "compute.abi.json"})
            for name, sha in manifest.items():
                self.assertEqual(indexed_pack.digest(grid / name), sha)

    def test_batch_stream(self):
        self.stream()
        self.mesh = True
        argv = self.argv + ["--grid-count", "1"]
        indexed_pack.main(argv)
        self.assertEqual(self.compilers, ["--indexed-stream-pair"] * 2 + ["--indexed-stream-grid"])
        baseline = self.output.rename(self.root / "serial")
        expected = [event for event in self.calls if not event.startswith("pair")]
        self.calls.clear()
        self.compilers.clear()
        indexed_pack.main(argv + ["--batch-stream"])
        self.assertEqual(self.compilers, ["--indexed-stream-batch"])
        self.assertEqual([event for event in self.calls if not event.startswith("pair")], expected)

        def files(root):
            return {p.relative_to(root): p.read_bytes() for p in root.rglob("*") if p.is_file()}

        self.assertEqual(files(self.output), files(baseline))
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o700)

    def test_batch_flag_preserves_plain_frames(self):
        self.argv.append("--batch-stream")
        self.check_success()
        self.assertEqual(self.compilers, ["--indexed-pair"] * 2)

    def test_batch_rollback(self):
        self.stream()
        self.failed(self.argv + ["--grid-count", "4097", "--batch-stream"])
        self.assertFalse(self.compilers)
        argv = self.argv + ["--grid-count", "1", "--batch-stream"]
        for fault in ("missing_member", "extra_member", "linked_member", "ordinal",
                      "translate", "frame", "ranges"):
            with self.subTest(fault=fault):
                self.compilers.clear()
                self.fault = fault
                self.bad_grid = {"ordinal": 1} if fault == "ordinal" else {}
                self.failed(argv)
                self.assertEqual(self.compilers, ["--indexed-stream-batch"])
                self.assertFalse(self.output.exists())
                self.assertEqual(indexed_pack.capture_digest(self.capture, self.ranges), self.sha)

    def test_grid_image_namespace(self):
        declarations = [dict(kind=4, binding=4, set=0, image_shape=2, count=2),
                        dict(kind=4, binding=7, set=0, image_shape=4, count=3),
                        dict(kind=5, binding=42, set=0, image_shape=4, count=1)]
        resources = [dict(type="sampled_image", binding=4, set=0, shape="2d_array", count=2, metal_index=0),
                     dict(type="sampled_image", binding=7, set=0, shape="3d", count=3, metal_index=2),
                     dict(type="storage_image", binding=42, set=0, shape="3d", count=1, metal_index=5)]
        for view in resources:
            view.update(needs_byte_size=False, sample_scalar="uint" if view["type"] == "storage_image" else "float")
        indexed_pack.check_grid_images(declarations, resources[::-1])
        for change in (dict(binding=-1), dict(binding=1 << 32), dict(kind=4.0)):
            with self.assertRaises(ValueError):
                indexed_pack.check_grid_images([declarations[0] | change] + declarations[1:], resources)
        with self.assertRaises(ValueError):
            indexed_pack.check_grid_images(declarations, [resources[0] | {"sample_scalar":"uint"}] + resources[1:])
        for change in (dict(metal_index=4), dict(shape="2d"), dict(count=2), dict(type="sampled_image")):
            with self.assertRaises(ValueError):
                indexed_pack.check_grid_images(declarations, resources[:2] + [resources[2] | change])
        with self.assertRaises(ValueError):
            indexed_pack.check_grid_images(declarations, resources[1:])

    def test_grid_activity(self):
        raw = [256, 16 << 16, 3, 0x4dfac] + [0]*4
        dispatch = dict(original_descriptors=raw, buffer_active=[True, False])
        binding = dict(role=0, count=2, guest_descriptor=raw[:3] + [0]*5,
                       buffer_written=[False, True], buffer_atomic=[False, False],
                       buffer_read=[True, False])
        indexed_pack.check_grid_activity(dispatch, [binding])
        with self.assertRaises(ValueError):
            indexed_pack.check_grid_activity(dispatch | dict(original_descriptors=[0] + raw[1:]),
                                             [binding | dict(guest_descriptor=[0] + raw[1:])])
        for change in (dict(buffer_active=[True, True]), dict(buffer_active=[1, 0]),
                       dict(original_descriptors=raw[:-1]), dict(buffer_active=[False, False])):
            with self.assertRaises(ValueError):
                indexed_pack.check_grid_activity(dispatch | change, [binding])
        for change in (dict(guest_descriptor=[0]*8), dict(buffer_written=[True, True]),
                       dict(guest_descriptor=[257]+raw[1:]), dict(buffer_atomic=[])):
            with self.assertRaises(ValueError):
                indexed_pack.check_grid_activity(dispatch, [binding | change])

    def test_grid_resource_activity(self):
        base = dict(original_descriptors=[], buffer_active=[])
        proof = dict(image_active=[False, True, True], sampler_active=[False, True],
                     flattened_srt_active=[True, False, True])
        bindings = [
            dict(role=1, kind=4, count=2, guest_descriptor=[0]*8 + [5]*8),
            dict(role=2, kind=6, count=2, guest_descriptor=[0]*4 + [3]*4),
            dict(role=1, kind=5, count=1, guest_descriptor=[4]*8),
            dict(role=6, kind=1, count=1, guest_descriptor=[0, 0, 17]),
        ]
        validate = indexed_pack.check_grid_activity
        validate(base, bindings)
        validate(base | proof, bindings)  # A genuine active read can also produce zero.
        for field in proof:
            with self.assertRaises(ValueError):
                validate(base | {k: v for k, v in proof.items() if k != field}, bindings)
            for invalid in (None, [1]*len(proof[field]), proof[field][:-1], proof[field]+[False]):
                with self.assertRaises(ValueError):
                    validate(base | proof | {field: invalid}, bindings)
        for i, pos in ((0, 3), (1, 1), (3, 1)):
            changed = bindings[i]["guest_descriptor"].copy()
            changed[pos] = 8
            with self.assertRaises(ValueError):
                validate(base | proof, bindings[:i]+[bindings[i] | dict(guest_descriptor=changed)]+bindings[i+1:])
        with self.assertRaises(ValueError):
            validate(base | proof, bindings[::-1])
        with self.assertRaises(ValueError):
            validate(base | proof, bindings + [bindings[-1]])
        with self.assertRaises(ValueError):
            validate(base | proof, [bindings[0] | dict(kind=6)] + bindings[1:])

    def test_grid_rollback(self):
        self.failed(self.argv + ["--grid-count", "1"])
        self.stream()
        self.failed(self.argv + ["--grid-count", "-1"])
        self.assertEqual(self.calls, [])
        argv = self.argv + ["--grid-count", "1"]
        for key, value in (("ordinal", False), ("segment_address", 3), ("packet_word_offset", -1),
                           ("groups", [0, 1, 1]), ("local", [True, 2, 3])):
            self.bad_grid = {key: value}
            self.failed(argv)
        self.bad_grid = {}
        for self.fault in ("capture_sha256", "spirv_sha256", "local"):
            self.failed(argv)

    def test_stream_success(self):
        self.stream()
        self.check_success()
        self.assertTrue(all(not p.exists() for p in self.snapshots.values()))

    def test_stream_reject_before_tool(self):
        self.stream()
        self.ranges.write_bytes(b"changed")
        self.failed(self.argv)
        self.ranges.unlink()
        self.failed(self.argv)
        self.assertEqual(self.calls, [])

    def test_empty_stream_uses_frame_mode(self):
        self.stream()
        self.ranges.write_bytes(bytes(16))
        self.argv[3] = indexed_pack.capture_digest(self.capture, self.ranges)
        self.failed(self.argv)
        self.assertEqual(self.calls, [])

    def test_stream_metadata(self):
        self.stream()
        for key, bad in (("segment_address", [None, 0, -4, 5, 0x100000004 * 1.0]),
                         ("ordinal", [None, 1, False, 0.0])):
            for value in bad:
                with self.subTest(key=key, value=value):
                    self.bad_draw = {key: value}
                    self.failed(self.argv)

    def test_stream_recheck_after_tools(self):
        self.stream()
        for fault in ("frame", "ranges"):
            with self.subTest(fault=fault):
                self.fault = fault
                self.failed(self.argv)
                self.assertEqual(self.capture.read_bytes(), b"generated capture")
                self.assertEqual(self.ranges.read_bytes(), b"ranges\x00\xff")

    def test_success(self):
        self.check_success()

    def image_pair(self, array):
        self.fragment_bindings = [dict(set=0, binding=68, kind=4, role=1, count=4, image_shape=1)]
        self.fragment_resources = [dict(set=0, binding=68, type="sampled_image", count=4,
                                        shape="2d", sample_scalar="float")]
        self.expect_array = array
        if array:
            self.fragment_bindings[0].update(guest_descriptor=[0]*32, image_samplers=[0,2,2,2])
            self.fragment_resources[0].update(metal_index=0, needs_byte_size=False)
            self.fragment_bindings.append(dict(set=0, binding=122, kind=6, role=2, count=2,
                                               guest_descriptor=[0]*8, image_samplers=[]))
            self.fragment_resources.append(dict(set=0, binding=122, type="sampler", count=2,
                                                metal_index=0, needs_byte_size=False))
            self.fragment_bindings.append(dict(set=0, binding=69, kind=4, role=1, count=1, image_shape=2,
                                               guest_descriptor=[0]*8, image_samplers=[1]))
            self.fragment_resources.append(dict(set=0, binding=69, type="sampled_image", count=1,
                                                shape="2d_array", sample_scalar="float",
                                                metal_index=4, needs_byte_size=False))

    def test_fragment_array_fetch(self):
        self.image_pair(True)
        self.fragment_bindings[2].update(count=2, image_samplers=[1, 0],
                                         guest_descriptor=[1]*8 + [1, 0, 0, 13 << 28, 0, 0, 0, 0])
        self.fragment_resources[2]["count"] = 2
        self.check_success()

    def test_samplerless_fragment_array(self):
        self.image_pair(True)
        self.fragment_bindings = self.fragment_bindings[2:]
        self.fragment_resources = self.fragment_resources[2:]
        self.fragment_bindings[0].update(image_samplers=[0],
                                         guest_descriptor=[1, 0, 0, 13 << 28, 0, 0, 0, 0])
        self.check_success()

    def test_graphics_storage(self):
        for vertex, spill in ((True, False), (False, False), (False, True)):
            base, n = (0, 11) if vertex else (65, 6)
            first = 0 if spill else 1
            storage = dict(set=0, kind=1, role=0, binding=base, count=n, guest_descriptor=[1]*4*n,
                           buffer_atomic=[False]*n, buffer_written=[False]*n)
            aux = dict(set=0, kind=1, role=7 if spill else 6, binding=127 if spill else base+61,
                       count=1, guest_descriptor=[3]*32 + [0, 0] if spill else [5]*12)
            module = dict(stage="vertex" if vertex else "fragment", bindings=[storage, aux],
                          shader_data_user_words=list(range(32)), memory_offset_dword=32,
                          shader_data_dwords=34, push_constants=[])
            guest = dict(set=0, type="storage_buffer", binding=base, count=n,
                         metal_index=first, needs_byte_size=True)
            extra = dict(set=0, type="storage_buffer", binding=aux["binding"], count=1,
                         metal_index=first+n, needs_byte_size=False, minimum_dwords=9)
            abi = dict(resources=[guest, extra], buffer_size_table_index=25,
                       push_constant=None if spill else dict(metal_index=0, declared_bytes=128))
            check = indexed_pack.check_graphics_buffers
            check(module, abi)
            for change in (dict(count=2), dict(guest_descriptor=[]), dict(guest_descriptor=[True]),
                           dict(guest_descriptor=[0]*257), dict(binding=62), dict(role=0)):
                with self.assertRaises(ValueError):
                    check(module | dict(bindings=[storage, aux | change]), abi)
            for change in (dict(metal_index=first), dict(needs_byte_size=True), dict(count=True),
                           dict(minimum_dwords=0), dict(minimum_dwords=True), dict(minimum_dwords=35)):
                with self.assertRaises(ValueError):
                    check(module, abi | dict(resources=[guest, extra | change]))
            with self.assertRaises(ValueError):
                check(module, abi | dict(resources=[guest]))
            with self.assertRaises(ValueError):
                check(module | dict(bindings=[storage | dict(buffer_written=[True]*n), aux]), abi)
            if spill:
                # Mesh PS passes omit --indexed-auxiliary. Keep ordinary PS strict.
                legacy = extra.copy()
                del legacy["minimum_dwords"]
                legacy_abi = abi | dict(resources=[guest, legacy])
                check(module, legacy_abi, mesh=True)
                with self.assertRaises(ValueError):
                    check(module, legacy_abi)
                with self.assertRaises(ValueError):
                    check(module | dict(shader_data_dwords=33), legacy_abi, mesh=True)
                for change in (dict(shader_data_dwords=33), dict(push_constants=[1]),
                               dict(memory_offset_dword=31), dict(shader_data_user_words=[1]*32)):
                    with self.assertRaises(ValueError):
                        check(module | change, abi)

    @staticmethod
    def inactive_storage(stage, flags):
        slot = 0 if stage == "vertex" else 65
        n = len(flags)
        words = [w for bit in flags for w in ([4096, 16<<16, 1, 0] if bit else [0]*4)]
        storage = dict(set=0, kind=1, role=0, binding=slot, count=n, guest_descriptor=words,
                       buffer_atomic=[False]*n, buffer_written=[False]*n,
                       buffer_read_bound=[16 if bit else 0 for bit in flags])
        module = dict(stage=stage, bindings=[storage], buffer_active=flags)
        guest = dict(set=0, type="storage_buffer", binding=slot, count=n,
                     metal_index=1, needs_byte_size=True)
        abi = dict(resources=[guest], buffer_size_table_index=30 if n >= 25 else 25,
                   push_constant=dict(metal_index=0, declared_bytes=128))
        return module, abi

    def test_graphics_buffer_activity(self):
        check = indexed_pack.check_graphics_buffers
        for stage in ("vertex", "fragment"):
            flags = [True]*4 + [False, True]
            module, abi = self.inactive_storage(stage, flags)
            check(module, abi)
            storage = module["bindings"][0]
            for bad in (None, [], flags[:-1], [True]*6, [False]*6, [True]*4+[0, True]):
                with self.assertRaises(ValueError):
                    check(module | dict(buffer_active=bad), abi)
            for bad in (dict(flat_active=[]), dict(bindings=[])):
                with self.assertRaises(ValueError):
                    check(module | bad, abi)
            with self.assertRaises(ValueError):
                check(dict(stage=stage, bindings=[storage]), abi)
            for bad in (dict(buffer_read_bound=[16]*6), dict(buffer_read_bound=[]),
                        dict(buffer_read_bound=[0]*4+[False, 0]), dict(guest_descriptor=[1]*24),
                        dict(guest_descriptor=[0]*24), dict(buffer_written=[True]*6)):
                with self.assertRaises(ValueError):
                    check(module | dict(bindings=[storage | bad]), abi)

    def test_wide_mesh_fragment_storage(self):
        check = indexed_pack.check_graphics_buffers
        for n in (25, 29):
            module, abi = self.inactive_storage("fragment", [True]+[False]*(n-1))
            check(module, abi, mesh=True)
            with self.assertRaises(ValueError):
                check(module, abi)
            for bad in (25, 30.0, None):
                with self.assertRaises(ValueError):
                    check(module, abi | dict(buffer_size_table_index=bad), mesh=True)
            with self.assertRaises(ValueError):
                check(module, abi | dict(resources=[abi["resources"][0] | dict(metal_index=2)]), mesh=True)
            populated, abi = self.inactive_storage("fragment", [True]*n)
            del populated["buffer_active"]
            with self.assertRaises(ValueError):
                check(populated, abi, mesh=True)
        module, abi = self.inactive_storage("fragment", [True]+[False]*29)
        with self.assertRaises(ValueError):
            check(module, abi, mesh=True)
        module, abi = self.inactive_storage("fragment", [True,False])
        with self.assertRaises(ValueError):
            check(module, abi | dict(buffer_size_table_index=30), mesh=True)
        module, abi = self.inactive_storage("vertex", [True]+[False]*24)
        with self.assertRaises(ValueError):
            check(module, abi)

    def test_mesh_fragment_activity_before_publication(self):
        self.stream()
        self.mesh = True
        self.fragment_activity = dict(buffer_active=[False])
        with contextlib.redirect_stderr(io.StringIO()) as errors, self.assertRaises(SystemExit):
            indexed_pack.main(self.argv)
        self.assertIn("missing graphics buffers", errors.getvalue())
        self.assertFalse(self.output.exists())

    def test_fragment_activity(self):
        self.image_pair(True)
        images, samplers, other = self.fragment_bindings
        images.update(guest_descriptor=[0]*8 + [1]*24, image_samplers=[1,2,2,2])
        samplers.update(guest_descriptor=[0]*4 + [1]*4)
        other.update(guest_descriptor=[1]*8, image_samplers=[2])
        self.fragment_bindings.reverse()  # Flags follow ABI slots, not JSON order.
        self.fragment_activity = dict(image_active=[False,True,True,True,True], sampler_active=[False,True])
        self.check_success()
        check = indexed_pack.check_fragment_activity
        module = dict(stage="fragment", bindings=self.fragment_bindings, **self.fragment_activity)
        self.assertFalse(check(dict(stage="fragment", bindings=self.fragment_bindings)))
        self.assertTrue(check(module | dict(bindings=[images,samplers], image_active=[False,True,True,True])))
        for change in (dict(stage="vertex"), dict(image_active=[False]), dict(sampler_active=[0,True]),
                       dict(bindings=self.fragment_bindings + [dict(binding=66, role=6, kind=1)]),
                       dict(image_active=[0,True,True,True,True]), dict(sampler_active=[False]),
                       dict(image_active=[True]*5), dict(image_active=[False,False,True,True,True]),
                       dict(sampler_active=[False,False]), dict(bindings=[images,images,samplers,other])):
            with self.subTest(change=change), self.assertRaises(ValueError):
                check(module | change)
        for key in self.fragment_activity:
            with self.assertRaises(ValueError):
                check({k:v for k,v in module.items() if k != key})
        for binding in (images,samplers):
            binding["guest_descriptor"][0] = 1
            with self.assertRaises(ValueError):
                check(module)
            binding["guest_descriptor"][0] = 0
        other.update(guest_descriptor=[0]*8, binding=69, image_shape=2)
        self.assertTrue(check(module | dict(image_active=[False,True,True,True,False])))
        other.update(guest_descriptor=[1]*8)
        with self.assertRaises(ValueError):
            check(module | dict(image_active=[False,True,True,True,False]))
        other.update(guest_descriptor=[0]*8, binding=72, image_shape=4)
        with self.assertRaises(ValueError):
            check(module | dict(image_active=[False,True,True,True,False]))

    def test_volume_with_optional_plain_images(self):
        self.image_pair(True)
        self.fragment_bindings[2].update(binding=72, image_shape=4)
        self.fragment_resources[2].update(binding=72, shape="3d")
        for offset in (0, 1):
            counts = indexed_pack.array_image("fragment", self.fragment_bindings[offset:])
            self.assertEqual(counts, indexed_pack.array_image("fragment", self.fragment_resources[offset:], abi=True))
            self.assertEqual(counts[72], 1)
        self.fragment_resources[2]["metal_index"] = 1
        with self.assertRaisesRegex(ValueError, "overlapping"):
            indexed_pack.array_image("fragment", self.fragment_resources, abi=True)
        self.fragment_bindings[2]["image_shape"] = 2
        with self.assertRaisesRegex(ValueError, "metadata"):
            indexed_pack.array_image("fragment", self.fragment_bindings)

    def test_plain_images_keep_default_translation(self):
        self.image_pair(False)
        self.check_success()

    def test_array_opt_in_preserves_plain_images(self):
        self.stream()
        self.image_pair(True)
        self.check_success()
        abi = json.loads((self.output / "pair0" / "fragment.abi.json").read_bytes())
        self.assertEqual([b["shape"] for b in abi["resources"] if b["type"] == "sampled_image"],
                         ["2d", "2d_array"])

    def test_array_slots_follow_reflection_order_independently(self):
        self.image_pair(True)
        self.fragment_resources[0]["metal_index"] = 1
        self.fragment_resources[2]["metal_index"] = 0
        self.fragment_resources.reverse()
        self.check_success()

    def array_groups(self):
        self.image_pair(True)
        self.fragment_bindings[2].update(count=2, guest_descriptor=[1]*16, image_samplers=[1,2])
        self.fragment_resources[2].update(count=2)
        self.fragment_bindings.append(dict(set=0, binding=75, kind=4, role=1, count=1, image_shape=1,
                                           guest_descriptor=[1]*8, image_samplers=[0]))
        self.fragment_resources.append(dict(set=0, binding=75, type="sampled_image", count=1,
                                            shape="2d", sample_scalar="uint",
                                            metal_index=6, needs_byte_size=False))

    def test_multiple_arrays_and_uint(self):
        self.array_groups()
        self.fragment_bindings.append(self.fragment_bindings[2] | dict(binding=72, image_shape=4))
        self.fragment_resources.append(self.fragment_resources[2] | dict(binding=72, shape="3d", metal_index=7))
        self.fragment_bindings.reverse()
        self.fragment_activity = dict(image_active=[False]+[True]*8, sampler_active=[True,True])
        self.check_success()

    def test_uint_fetch_without_sampler(self):
        self.array_groups()
        self.fragment_bindings = self.fragment_bindings[-1:]
        self.fragment_resources = self.fragment_resources[-1:]
        self.expect_array = False
        self.check_success()

    def test_multi_array_masks_and_uint_activity(self):
        self.array_groups()
        for index, change in ((2, dict(image_samplers=[1,0])), (2, dict(image_samplers=[1,4])),
                              (2, dict(image_samplers=[1])), (2, dict(guest_descriptor=[1]*8)),
                              (3, dict(image_samplers=[1])), (3, dict(image_shape=2)),
                              (3, dict(kind=5)), (3, dict(binding=76))):
            with self.subTest(index=index, change=change), self.assertRaises(ValueError):
                bindings = self.fragment_bindings.copy()
                bindings[index] = bindings[index] | change
                indexed_pack.array_image("fragment", bindings)
        module = dict(stage="fragment", bindings=self.fragment_bindings,
                      image_active=[True]*7, sampler_active=[True,True])
        with self.assertRaisesRegex(ValueError, "inactive fragment"):
            indexed_pack.check_fragment_activity(module | dict(image_active=[True]*6+[False]))
        with self.assertRaisesRegex(ValueError, "inactive sampler"):
            indexed_pack.check_fragment_activity(module | dict(sampler_active=[False,True]))

    def test_multi_array_abi_limits(self):
        self.array_groups()
        for index, change in ((2, dict(count=65)), (2, dict(metal_index=127)),
                              (3, dict(metal_index=5)), (3, dict(sample_scalar="float")),
                              (3, dict(sample_scalar="int")), (3, dict(shape="2d_array"))):
            with self.subTest(index=index, change=change), self.assertRaises(ValueError):
                resources = self.fragment_resources.copy()
                resources[index] = resources[index] | change
                indexed_pack.array_image("fragment", resources, abi=True)
        self.fragment_resources[2].update(metal_index=126)
        self.assertEqual(indexed_pack.array_image("fragment", self.fragment_resources, abi=True)[69], 2)
        self.fragment_resources[-1].update(count=2)
        self.failed(self.argv)

    def test_invalid_array_companions(self):
        for index, field, value in (
            (0, "image_shape", 2), (0, "role", True), (0, "guest_descriptor", [0]*31),
            (0, "image_samplers", [0,2,2]), (0, "image_samplers", [0,2,2,4]),
            (1, "kind", 4), (1, "role", 1), (1, "count", 0), (1, "image_shape", 1),
            (1, "guest_descriptor", [0]*7), (1, "image_samplers", [1]),
            (2, "image_samplers", [True]), (2, "image_samplers", [-1]),
            (2, "image_samplers", [0]),
        ):
            with self.subTest(index=index, field=field, value=value):
                self.image_pair(True)
                self.fragment_bindings[index][field] = value
                self.failed(self.argv)
                self.assertNotIn("translate fragment", self.calls)
        for index in (0, 1):
            self.image_pair(True)
            self.fragment_bindings.pop(index)
            self.failed(self.argv)

    def test_invalid_array_metal_bindings(self):
        for index, field, value in (
            (0, "count", 3), (0, "sample_scalar", "uint"), (0, "shape", "2d_array"),
            (0, "metal_index", 125), (0, "needs_byte_size", True),
            (1, "type", "sampled_image"), (1, "count", 3), (1, "metal_index", 15),
            (1, "shape", "2d"), (1, "metal_index", False),
            (2, "metal_index", -1), (2, "metal_index", 3), (2, "metal_index", 128),
        ):
            with self.subTest(index=index, field=field, value=value):
                self.image_pair(True)
                self.fragment_resources[index][field] = value
                self.failed(self.argv)
        for index in (0, 1, 2):
            self.image_pair(True)
            self.fragment_resources[index].pop("metal_index")
            self.failed(self.argv)
            self.image_pair(True)
            self.fragment_resources.pop(index)
            self.failed(self.argv)

    def test_invalid_array_producer(self):
        for field, value in (("kind", 5), ("role", 2), ("image_shape", 1), ("image_shape", 2.0),
                             ("binding", 68), ("set", 1), ("count", 2), ("count", True)):
            with self.subTest(field=field, value=value):
                self.image_pair(True)
                self.fragment_bindings[-1][field] = value
                self.failed(self.argv)
                self.assertNotIn("translate fragment", self.calls)
        self.image_pair(True)
        self.fragment_bindings.append(self.fragment_bindings[-1])
        self.failed(self.argv)
        with self.assertRaises(ValueError):
            indexed_pack.array_image("vertex", self.fragment_bindings[:3])

    def test_invalid_array_reflection(self):
        for field, value in (("type", "sampler"), ("sample_scalar", "uint"), ("shape", "2d"),
                             ("binding", 68), ("set", False), ("count", 2)):
            with self.subTest(field=field, value=value):
                self.image_pair(True)
                self.fragment_resources[-1][field] = value
                self.failed(self.argv)
        self.image_pair(True)
        self.fragment_resources.pop()
        self.failed(self.argv)
        self.image_pair(True)
        self.fragment_resources.append(self.fragment_resources[-1])
        self.failed(self.argv)
        self.image_pair(True)
        self.fragment_bindings.pop()
        self.expect_array = False
        self.failed(self.argv)

    def check_success(self):
        indexed_pack.main(self.argv)
        order = ["validate vertex", "translate vertex", "validate fragment", "translate fragment"]
        self.assertEqual(self.calls, ["pair0", *order, "pair1", *order])
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o700)
        self.assertEqual({p.name for p in self.output.iterdir()}, {"pair0", "pair1"})
        for pair in self.output.iterdir():
            manifest = json.loads((pair / "manifest.json").read_text())
            self.assertEqual(len(manifest), 8)
            self.assertEqual(manifest, {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                                        for p in pair.iterdir() if p.name != "manifest.json"})

    def failed(self, argv):
        before = set(self.root.iterdir())
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
            indexed_pack.main(argv)
        self.assertNotEqual(caught.exception.code, 0)
        self.assertEqual(set(self.root.iterdir()), before)

    def test_reject_before_tool(self):
        for key, value in (("--count", "0"), ("--sha256", "0" * 64), ("--first-draw", "first_draw")):
            argv = self.argv.copy()
            argv[argv.index(key) + 1] = value
            self.failed(argv)
        self.failed(self.argv[:4] + self.argv[6:])
        self.output.mkdir()
        self.failed(self.argv)
        self.assertEqual(self.calls, [])

    def test_no_partial_publication(self):
        for fault in ("capture", "module", "draw", "validate", "translate", "missing", "link", "extra"):
            with self.subTest(fault=fault):
                self.fault = fault
                self.failed(self.argv)
                self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main()
