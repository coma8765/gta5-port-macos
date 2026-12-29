"""Build a live or projected shader request from its own ordered PS5S capture."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from frame_manifest import capture_identity, require, sha
from metal_pack import MetalCompiler, json_bytes, save_json
from metal_artifact_cache import StagedCache
from prove_dynamic_storage import prepare_proof


# Native importer handshake name. The proof identifies its actual packet.
PROOF = "draw70-storage-proof.json"


@contextmanager
def measure_phase(name):
    started = time.monotonic_ns()
    try:
        yield
    finally:
        elapsed = (time.monotonic_ns() - started) // 1000
        print(f"RT_SHADER_TIMING {name}_us={elapsed}", file=sys.stderr, flush=True)


def metal_bin(work):
    override = os.environ.get("METAL_BIN_DIR")
    if override:
        directory = Path(override)
        require(directory.is_absolute(), "invalid_metal_bin_dir")
    else:
        root = work / "apple-toolchain/mounted/Metal.xctoolchain/usr/metal"
        directory = root / "current/bin" if (root / "current/bin").is_dir() else root / "32023/bin"
    # Like the CLI, identify Metal by its installed path, not a session symlink.
    return directory.resolve(strict=True)


def request_digest(frame, projected):
    def read(name):
        path = frame / name
        require(not path.is_symlink() and path.is_file(), f"missing_or_invalid_{name}")
        return path.read_bytes()

    data = read("frame.ps5s")
    (origin, queue, sequence, pc), _ = capture_identity(data)
    require(origin == 2 and sequence and str(sequence) == frame.name, "wrong_live_capture_sequence")
    digest = sha(data)
    if projected:
        require(not os.path.lexists(frame / "registration.json"), "unexpected_projected_registration")
    else:
        require(read("ready") == b"1\n", "live_capture_not_ready")
        receipt = json.loads(read("registration.json"))
        address, words = struct.unpack_from("<QI", data, 32)
        expected = dict(status="matched", capture_sha256=digest, queue=queue, sequence=sequence,
                        submit_pc=pc, dcb_address=address, dcb_words=words)
        require(receipt["version"] in (1, 2) and all(receipt[k] == v for k, v in expected.items()),
                "live_registration_mismatch")
    return digest


def export_frame(first_draw, capture, directory, digest, projected):
    result = subprocess.run([first_draw, "--frame", capture, directory],
                            env=dict(os.environ, ANYPS5_NO_SHADER_CACHE="1"))
    require(result.returncode in (0, 3), f"first_draw_failed exit={result.returncode}")
    manifest = directory / "frame.json"
    frame = json.loads(manifest.read_bytes())
    require(frame["capture_sha256"] == digest, "capture_digest_mismatch")
    require(0 < frame["draw_count"] <= 128, "unsupported_live_draw_count")
    blocked = [row for row in frame["draws"] if row["status"] != "available"]
    if blocked:
        row = blocked[0]
        detail = row["missing_or_unsupported_inputs"] or [
            row[s]["error"] for s in ("vertex", "fragment") if "error" in row.get(s, {})]
        reason = f"draw={row['ordinal']} {detail}"
        require(not projected, f"projection_requires_full_capture {reason}")
        require(len(blocked) == 1 and row["status"] == "blocked_inputs",
                f"unavailable_live_draw {reason}")
    require(result.returncode == (3 if blocked else 0), "first_draw_status_mismatch")
    return manifest


def check_unpublished(frame):
    for name in ("export", "pack", PROOF, "storage-proofs", "storage-proof-candidates.txt"):
        require(not os.path.lexists(frame / name), f"unexpected_existing_output {name}")


def publish(frame, bundle, proof):
    check_unpublished(frame)
    # The native importer uses pack/ as the commit point. Roll back earlier
    # names if a rename fails. Stage on the request's own filesystem.
    moved = []
    try:
        for name in (["export", PROOF, "pack"] if proof else ["export", "pack"]):
            (bundle / name).rename(frame / name)
            moved.append(name)
    except OSError:
        for name in reversed(moved):
            (frame / name).rename(bundle / name)
        raise


class LiveExporter:
    def __init__(self, work, scratch):
        require(work.name == "exporter" and work.is_dir(), "invalid_shader_workspace")
        self.work = work
        self.scratch = scratch
        self.first_draw = work / "compiler-x86-build/first_draw"
        self.spirv = work / "spirv-tools-build/tools"
        self.cache = work / "artifact-cache"
        config = work / "metal-cache.conf"
        if config.exists():
            # The launcher may share a private artifact store across sessions.
            # No scripts or modules are loaded from the cache configuration.
            _, cache, owner = config.read_text().splitlines()
            require(Path(cache).is_absolute() and Path(owner) == work.parent, "invalid_metal_cache_config")
            # Read shared hits now. Only the session owner can admit a
            # finished draw after checking its bindings and replay.
            self.cache = StagedCache(Path(cache), work / "pending")
        self.compiler = None

    def prepare(self):
        metal = metal_bin(self.work)
        if self.compiler and self.compiler.bin == metal and self.compiler.current():
            return
        started = time.monotonic_ns()
        jobs = os.environ.get("PS5_WINDOW_SHADER_JOBS", "8")
        require(jobs in tuple("12345678"), "invalid_metal_jobs")
        compiler = MetalCompiler(self.work / "metal-build/translate_stage", self.spirv, metal, int(jobs))
        pin = sha(json_bytes(compiler.identity.toolchain))
        print(f"RT_EXPORT_IDENTITY toolchain_sha256={pin}", file=sys.stderr, flush=True)
        compiler.prepare_headers(self.scratch / f"headers-{started}")
        self.compiler = compiler
        print(f"RT_EXPORT_SETUP elapsed_us={(time.monotonic_ns() - started) // 1000}",
              file=sys.stderr, flush=True)

    def build(self, frame, *, projected):
        root = self.work.parent / "projected" if projected else self.work.parent
        require(frame.parent == root and frame.resolve(strict=True) == frame, "invalid_shader_request_path")
        check_unpublished(frame)
        # A refused projection can be followed by a full request. Never
        # promote scratch belonging to an earlier attempt.
        if isinstance(self.cache, StagedCache) and self.cache.pending.exists():
            shutil.rmtree(self.cache.pending)
        digest = request_digest(frame, projected)
        self.prepare()
        capture = frame / "frame.ps5s"
        with tempfile.TemporaryDirectory(prefix=".compile-", dir=frame) as tmp:
            bundle = Path(tmp)
            with measure_phase("guest_export"):
                manifest = export_frame(self.first_draw, capture, bundle / "export", digest, projected)
            pack = bundle / "pack"
            with measure_phase("compile"):
                self.compiler.build_verified(capture, manifest, pack, self.cache)
            proof = prepare_proof(capture, manifest, pack / "pack.json", self.spirv / "spirv-val",
                                  self.spirv / "spirv-dis", projected=projected)
            if proof:
                save_json(bundle / PROOF, proof)
            require(request_digest(frame, projected) == digest, "shader_request_changed")
            publish(frame, bundle, proof)


def run(work, frame):
    work = work.resolve(strict=True)
    with tempfile.TemporaryDirectory(dir=work) as scratch:
        LiveExporter(work, Path(scratch)).build(frame.resolve(strict=True), projected=True)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workspace", type=Path)
    parser.add_argument("sequence_directory", type=Path)
    args = parser.parse_args()
    run(args.workspace, args.sequence_directory)
