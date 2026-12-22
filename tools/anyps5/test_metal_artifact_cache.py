"""Cross-process Metal cache controls. No game or compiler required."""

from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from metal_artifact_cache import ArtifactCache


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
