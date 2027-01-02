"""Cross-process Metal cache controls. No game or compiler required."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from metal_artifact_cache import ArtifactCache, StagedCache


class CacheTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.tmp = Path(temporary.name)
        self.root = self.tmp / "cache"
        self.resources = self.tmp / "resources"
        self.resources.mkdir()
        self.header = self.resources / "metal_stdlib"
        self.header.write_bytes(b"stdlib")
        self.script = self.tmp / "pack.py"
        self.script.write_bytes(b"pack")
        self.inputs = ["stage", "vertex", "original", "effective", False]
        self.files = {name: self.tmp / name for name in ("msl", "abi", "air")}
        self.outputs = {name: self.tmp / (name + ".out") for name in self.files}
        for name, path in self.files.items():
            path.write_bytes(name.encode())
        self.initial = self.cache()
        self.initial.store(self.inputs, self.files)

    def cache(self, version="v1"):
        return ArtifactCache(self.root, {"compiler": version}, self.resources, [self.script])

    def test_reuse_namespace_with_independent_roots_and_counters(self):
        namespace = ArtifactCache.namespace({"compiler": "v1"}, self.resources, [self.script])
        with patch.object(ArtifactCache, "namespace", side_effect=AssertionError):
            same = ArtifactCache.from_namespace(self.root, namespace)
            fresh = ArtifactCache.from_namespace(self.tmp / "cold", namespace)
        self.assertEqual(same.directory, self.initial.directory)
        self.assertTrue(same.restore(self.inputs, self.outputs))
        self.assertFalse(fresh.restore(self.inputs, self.outputs))
        self.assertEqual((same.hits, same.misses), (1, 0))
        self.assertEqual((fresh.hits, fresh.misses), (0, 1))

    def test_invalid_namespace_rejected_before_creating_directories(self):
        root = self.tmp / "unused"
        for identity in (None, "", "a" * 63, "a" * 65, "../" + "a" * 61, "G" * 64):
            with self.assertRaisesRegex(ValueError, "invalid_metal_cache_identity"):
                ArtifactCache.from_namespace(root, identity)
        self.assertFalse(root.exists())

    def test_session_reads_shared_but_stages_new_entries_privately(self):
        root = StagedCache(self.root, self.tmp / "pending")
        staged = ArtifactCache.from_namespace(root, self.initial.directory.name)
        self.assertTrue(staged.restore(self.inputs, self.outputs))
        key = ["link", "new"]
        staged.store(key, self.files)
        self.assertFalse(self.initial.restore(key, self.outputs))
        path = self.initial.path(key)
        (root.pending / path.parent.name / path.name).rename(path)
        self.assertTrue(self.initial.restore(key, self.outputs))

    def test_parallel_header_identity(self):
        for i in range(17):
            (self.resources / str(i)).write_bytes(bytes([i]))
        identity = self.cache().directory
        self.assertEqual(identity, self.cache().directory)
        for i in range(17):
            path = self.resources / str(i)
            info = path.stat()
            path.write_bytes(b"x")
            os.utime(path, ns=(info.st_atime_ns, info.st_mtime_ns))
            self.assertNotEqual(identity, self.cache().directory)
            path.write_bytes(bytes([i]))

    def test_shared_instance_counts_parallel_hits_and_misses(self):
        def restore(index):
            outputs = {role: self.tmp / f"{index}.{role}" for role in self.outputs}
            key = self.inputs if index % 2 else ["absent", index]
            return self.initial.restore(key, outputs)

        with ThreadPoolExecutor(max_workers=4) as workers:
            results = list(workers.map(restore, range(32)))
        self.assertEqual(results, [False, True] * 16)
        self.assertEqual((self.initial.hits, self.initial.misses), (16, 16))

    def test_compiler_modules_private_and_bound_to_resources(self):
        directory = self.initial.compiler_modules()
        self.assertEqual(directory, self.cache().compiler_modules())
        self.header.write_bytes(b"updated")
        self.assertNotEqual(directory, self.cache().compiler_modules())
        directory.chmod(0o755)
        with self.assertRaisesRegex(ValueError, "metal_cache_directory_not_private"):
            self.initial.compiler_modules()

    def test_reject_symlinked_compiler_cache(self):
        target = self.tmp / "elsewhere"
        target.mkdir(mode=0o700)
        (self.initial.directory / "module-cache").symlink_to(target, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "metal_cache_directory_not_private"):
            self.initial.compiler_modules()

    def test_new_session_revalidates_identity(self):
        cache = self.cache()
        self.assertTrue(cache.restore(self.inputs, self.outputs))
        for name, path in self.outputs.items():
            self.assertEqual(path.read_bytes(), self.files[name].read_bytes())
        for index, replacement in enumerate(("link", "fragment", "other", "phase", True)):
            changed = self.inputs.copy()
            changed[index] = replacement
            self.assertFalse(cache.restore(changed, self.outputs))
        self.assertEqual((cache.hits, cache.misses), (1, 5))
        other = self.cache("v2")
        # Even a file copied under the new compiler's key must miss.
        other.path(self.inputs).write_bytes(cache.path(self.inputs).read_bytes())
        self.assertFalse(other.restore(self.inputs, self.outputs))
        with patch.dict("os.environ", SDKROOT="/private/sdk-test"):
            self.assertFalse(self.cache().restore(self.inputs, self.outputs))
        self.header.write_bytes(b"updated")
        self.assertFalse(self.cache().restore(self.inputs, self.outputs))
        self.header.write_bytes(b"stdlib")
        self.script.write_bytes(b"updated")
        self.assertFalse(self.cache().restore(self.inputs, self.outputs))

    def test_damaged_entry_is_a_miss_without_partial_outputs(self):
        path = self.initial.path(self.inputs)
        data = json.loads(path.read_bytes())
        data["artifacts"]["msl"]["sha256"] = "0" * 64
        for payload in (b"{", b"null", json.dumps(data).encode()):
            path.write_bytes(payload)
            self.assertFalse(self.initial.restore(self.inputs, self.outputs))
            self.assertFalse(any(p.exists() for p in self.outputs.values()))
        self.initial.store(self.inputs, self.files)
        self.assertTrue(self.cache().restore(self.inputs, self.outputs))

    def test_mixed_stage_outputs_miss_without_touching_siblings(self):
        other = self.inputs.copy()
        other[1] = "fragment"
        self.files["abi"].write_bytes(b"fragment ABI")
        self.initial.store(other, self.files)
        path = self.initial.path(self.inputs)
        data = json.loads(path.read_bytes())
        # The transplanted ABI still matches its own checksum.
        data["artifacts"]["abi"] = json.loads(self.initial.path(other).read_bytes())["artifacts"]["abi"]
        path.write_text(json.dumps(data))
        warm = self.cache()
        self.assertFalse(warm.restore(self.inputs, self.outputs))
        self.assertFalse(any(p.exists() for p in self.outputs.values()))
        self.assertTrue(warm.restore(other, self.outputs))
        self.assertEqual(self.outputs["abi"].read_bytes(), b"fragment ABI")

    def test_legacy_indexed_translation_keeps_per_file_checks(self):
        inputs = ["indexed-vertex", ["--inline-precise", "--scalar-regions"], "module"]
        files = {name: self.files[name] for name in ("msl", "abi")}
        outputs = {name: self.outputs[name] for name in files}
        self.initial.store(inputs, files)
        path = self.initial.path(inputs)
        data = json.loads(path.read_bytes())
        del data["entry_sha256"]
        path.write_text(json.dumps(data))
        self.assertTrue(self.cache().restore(inputs, outputs))
        data["artifacts"]["abi"]["sha256"] = "0" * 64
        path.write_text(json.dumps(data))
        self.assertFalse(self.cache().restore(inputs, outputs))

    def test_specialization_type_is_part_of_identity(self):
        path = self.initial.path(self.inputs)
        data = json.loads(path.read_bytes())
        data["inputs"][-1] = 0  # Python compares 0 equal to False.
        path.write_text(json.dumps(data))
        self.assertFalse(self.cache().restore(self.inputs, self.outputs))

    def test_interrupted_replace_keeps_previous_entry(self):
        path = self.initial.path(self.inputs)
        before = path.read_bytes()
        self.files["air"].write_bytes(b"new")
        with patch("metal_artifact_cache.os.replace", side_effect=OSError("interrupted")):
            with self.assertRaisesRegex(OSError, "interrupted"):
                self.initial.store(self.inputs, self.files)
        self.assertEqual(path.read_bytes(), before)
        self.assertTrue(self.cache().restore(self.inputs, self.outputs))
        self.assertEqual(self.outputs["air"].read_bytes(), b"air")

    def test_empty_output_does_not_replace_success(self):
        self.files["air"].write_bytes(b"")
        with self.assertRaisesRegex(ValueError, "empty_metal_cache_artifact"):
            self.initial.store(self.inputs, self.files)
        self.assertTrue(self.initial.restore(self.inputs, self.outputs))

    def test_reject_shared_or_symlink_root(self):
        self.root.chmod(0o755)
        with self.assertRaisesRegex(ValueError, "not_private"):
            self.cache()
        self.root.chmod(0o700)
        link = self.tmp / "link"
        link.symlink_to(self.root)
        self.root = link
        with self.assertRaisesRegex(ValueError, "not_private"):
            self.cache()

    def test_concurrent_replacement_publishes_a_complete_set(self):
        # Each writer/reader has its own files but competes for the same cache entry.
        def worker(index):
            session = self.cache()
            directory = self.tmp / str(index)
            directory.mkdir()
            output = {name: directory / name for name in self.files}
            for path in output.values():
                path.write_bytes(str(index).encode() * 4096)
            session.store(self.inputs, output)
            self.assertTrue(session.restore(self.inputs, output))
            self.assertEqual(len({p.read_bytes() for p in output.values()}), 1)
        with ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(worker, range(20)))
        self.assertEqual(list(self.initial.directory.iterdir()), [self.initial.path(self.inputs)])


if __name__ == "__main__":
    unittest.main()
