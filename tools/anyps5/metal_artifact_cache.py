"""Private, content-addressed storage for successful Metal compiler outputs."""

from base64 import b64decode, b64encode
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import tempfile
from threading import Lock


def digest(value):
    return sha256(value).hexdigest()


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def private_directory(path):
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = path.lstat()
    if path.is_symlink() or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError("metal_cache_directory_not_private")


class ArtifactCache:
    def __init__(self, root, toolchain, resources, sources):
        resource_files = sorted(path for path in resources.rglob("*") if path.is_file())
        if not resource_files:
            raise ValueError("metal_cache_missing_compiler_resources")
        identity = {
            "toolchain": toolchain,
            "resources": {str(path.relative_to(resources)): digest(path.read_bytes()) for path in resource_files},
            "source": [digest(path.read_bytes()) for path in sources],
            "platform": platform.platform(),
            "environment": {key: os.environ.get(key) for key in (
                "PATH", "SDKROOT", "DEVELOPER_DIR", "TOOLCHAINS", "MACOSX_DEPLOYMENT_TARGET",
                "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH",
                "DYLD_LIBRARY_PATH", "DYLD_FRAMEWORK_PATH", "DYLD_INSERT_LIBRARIES",
            )},
        }
        self.directory = root / digest(encode(identity))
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
            if entry["inputs"] != inputs or not isinstance(saved, dict) or saved.keys() != outputs.keys():
                raise ValueError("metal_cache_input_mismatch")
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
        with tempfile.NamedTemporaryFile(dir=self.directory, delete=False) as file:
            temporary = Path(file.name)
            try:
                file.write(encode({"identity": self.directory.name, "inputs": inputs, "artifacts": artifacts}))
                file.flush()
                os.replace(temporary, self.path(inputs))
            finally:
                temporary.unlink(missing_ok=True)
