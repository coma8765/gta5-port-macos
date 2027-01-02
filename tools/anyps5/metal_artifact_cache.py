"""Private, content-addressed storage for successful Metal compiler outputs."""

from base64 import b64decode, b64encode
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import sys
import tempfile
from threading import Lock
from typing import NamedTuple


class StagedCache(NamedTuple):
    shared: Path
    pending: Path


def digest(value):
    return sha256(value).hexdigest()


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def entry_digest(identity, inputs, artifacts):
    # Bind each output to its role and siblings. Individual file hashes
    # alone survive copying an entire output record from another stage.
    hashes = {name: item["sha256"] for name, item in artifacts.items()}
    return digest(encode([identity, inputs, hashes]))


def private_directory(path):
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = path.lstat()
    if path.is_symlink() or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError("metal_cache_directory_not_private")


def platform_identity():
    # platform.platform() can launch uname and file on every pack process.
    if sys.platform != "darwin":
        return platform.platform()
    host = os.uname()
    return (host.sysname, host.release, host.version, host.machine, platform.mac_ver(), sys.maxsize)


def resource_digests(resources):
    files = sorted(path for path in resources.rglob("*") if path.is_file())
    if not files:
        raise ValueError("metal_cache_missing_compiler_resources")

    def hash_batch(paths):
        return {str(path.relative_to(resources)): digest(path.read_bytes()) for path in paths}

    # Interleave chunks to spread large headers across workers. Every file
    # contributes its contents even when its size and mtime are unchanged.
    if len(files) < 16:
        return hash_batch(files)
    result = {}
    with ThreadPoolExecutor(max_workers=4) as pool:
        for batch in pool.map(hash_batch, (files[i::4] for i in range(4))):
            result.update(batch)
    return result


class ArtifactCache:
    @staticmethod
    def namespace(toolchain, resources, sources):
        identity = {
            "toolchain": toolchain,
            "resources": resource_digests(resources),
            "source": [digest(path.read_bytes()) for path in sources],
            "platform": platform_identity(),
            "environment": {key: os.environ.get(key) for key in (
                "PATH", "SDKROOT", "DEVELOPER_DIR", "TOOLCHAINS", "MACOSX_DEPLOYMENT_TARGET",
                "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH",
                "DYLD_LIBRARY_PATH", "DYLD_FRAMEWORK_PATH", "DYLD_INSERT_LIBRARIES",
            )},
        }
        return digest(encode(identity))

    def __init__(self, root, toolchain, resources, sources):
        self._initialize(root, self.namespace(toolchain, resources, sources))

    @classmethod
    def from_namespace(cls, root, namespace):
        """Reuse a namespace computed by this worker for an unchanged toolchain."""
        cache = cls.__new__(cls)
        cache._initialize(root, namespace)
        return cache

    def _initialize(self, root, identity):
        if (not isinstance(identity, str) or len(identity) != 64
                or any(c not in "0123456789abcdef" for c in identity)):
            raise ValueError("invalid_metal_cache_identity")
        self.pending = None
        if isinstance(root, StagedCache):
            self.pending = root.pending / identity
            root = root.shared
        self.directory = root / identity
        private_directory(root)
        private_directory(self.directory)
        self._counts = Lock()
        self.hits = 0
        self.misses = 0

    def compiler_modules(self):
        # Only the Metal frontend owns these files and its module locks.
        # Never share precompiled headers across toolchain identities.
        directory = self.directory / "module-cache"
        private_directory(directory)
        return directory

    def path(self, inputs):
        return self.directory / (digest(encode(inputs)) + ".json")

    def restore(self, inputs, outputs):
        try:
            path = self.path(inputs)
            if path.is_symlink() or not path.is_file():
                raise ValueError("metal_cache_missing_entry")
            entry = json.loads(path.read_bytes())
            if entry["identity"] != self.directory.name:
                raise ValueError("metal_cache_identity_mismatch")
            saved = entry["artifacts"]
            if (encode(entry["inputs"]) != encode(inputs) or not isinstance(saved, dict)
                    or saved.keys() != outputs.keys()):
                raise ValueError("metal_cache_input_mismatch")
            # Older entries have only per-file checksums.
            if ("entry_sha256" in entry and
                    entry["entry_sha256"] != entry_digest(self.directory.name, inputs, saved)):
                raise ValueError("metal_cache_entry_mismatch")
            artifacts = {}
            for name, item in saved.items():
                data = b64decode(item["bytes"], validate=True)
                if not data or digest(data) != item["sha256"]:
                    raise ValueError("metal_cache_artifact_mismatch")
                artifacts[name] = data
        except (KeyError, OSError, TypeError, ValueError, RecursionError):
            with self._counts:
                self.misses += 1
            return False
        for name, data in artifacts.items():
            outputs[name].write_bytes(data)
        with self._counts:
            self.hits += 1
        return True

    def store(self, inputs, outputs):
        artifacts = {}
        for name, path in outputs.items():
            data = path.read_bytes()
            if not data:
                raise ValueError("empty_metal_cache_artifact")
            artifacts[name] = {"bytes": b64encode(data).decode("ascii"), "sha256": digest(data)}
        directory = self.pending or self.directory
        if self.pending:
            private_directory(directory)
        with tempfile.NamedTemporaryFile(dir=directory, delete=False) as file:
            temporary = Path(file.name)
            try:
                file.write(encode({
                    "identity": self.directory.name, "inputs": inputs, "artifacts": artifacts,
                    "entry_sha256": entry_digest(self.directory.name, inputs, artifacts),
                }))
                file.flush()
                os.replace(temporary, directory / self.path(inputs).name)
            finally:
                temporary.unlink(missing_ok=True)
