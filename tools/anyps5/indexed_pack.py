"""Export independent indexed pairs or a private stream of authenticated draw windows."""

import argparse
import json
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import tempfile
import zlib

from frame_manifest import require, sha, stage_context, validate_module
from metal_artifact_cache import ArtifactCache, encode
from stage_compiler import (CROSS_REVISION, STAGES, check_reflection, check_varyings,
                            lower_indexed_vertex, run, translate_stage, verify_stage)

ARTIFACTS = {stage + ext for stage in STAGES for ext in (".json", ".abi.json", ".spv", ".metal")}


def identities(data, *, window=False):
    """Independently verify the packet identity, skipping payloads (including NOP scratch)."""
    require(48 <= len(data) <= 4 * 1024 * 1024, "invalid_capture_size")
    magic, version, origin, queue, sequence = struct.unpack_from("<4sIIII", data)
    require((magic, version, origin, queue) == (b"PS5S", 1, 2, 1) and sequence and
            zlib.crc32(data[:-4]) == struct.unpack_from("<I", data, len(data)-4)[0], "invalid_capture")
    segment, length = struct.unpack_from("<QI", data, 32)
    require(segment and not segment % 4 and 0 < length <= 65536 and 48 + length*4 <= len(data),
            "invalid_command_segment")
    words = struct.unpack_from(f"<{length}I", data, 44)
    draws = []
    at = 0
    while at < length:
        op = words[at]
        end = at + 2 + ((op >> 16) & 0x3fff)
        require(op >> 30 == 3 and end <= length, "invalid_packet_extent")
        if op in (0xc0033500, 0xc0042700):
            draws.append(dict(queue=queue, sequence=sequence, segment_address=segment, ordinal=len(draws),
                              packet_word_offset=at, index_count=words[end-2],
                              first_index=words[at+2] if op == 0xc0033500 else 0))
        at = end
    require(0 < len(draws) <= (4096 if window else 256), "invalid_indexed_count")
    return draws


def check_exports(state, abi, msl):
    # A declared output is a shader interface, even when the corresponding
    # attachment has all writes masked. Never prune it or enable it here.
    shader, target, formats = (state[k] for k in ("shader_mask", "target_mask", "export_formats"))
    require(all(type(n) is int and 0 <= n <= 0xffffffff for n in (shader, target, formats))
            and shader & target, "invalid_indexed_masks")
    enabled = shader & target
    slots = [i for i in range(8) if shader >> (4*i) & 15]
    declared = [i for i in range(8) if formats >> (4*i) & 15]
    require(declared == list(range(len(slots))), "unsupported_indexed_export_mapping")
    emitted = [int(i) for i in re.findall(r"\[\[color\((\d+)\)\]\]", msl)]
    reflected = [row["location"] for row in abi["outputs"]]
    require(all(row["scalar"] == "float" and row["width"] == 32 and row["components"] == 4
                for row in abi["outputs"]), "unsupported_indexed_output_type")
    require(all(type(i) is int for i in reflected) and sorted(reflected) == sorted(emitted) == declared,
            "indexed_export_mismatch")
    return [i for i, slot in enumerate(slots) if enabled >> (4*slot) & 15]


def check_module(module, stage, identity, digest, spv):
    require(module["version"] == 2 and module["entry_point"] == "main" and module["stage"] == stage and
            module["capture_sha256"] == digest and module["spirv_sha256"] == sha(spv) and
            module["spirv_words"] * 4 == len(spv), "indexed_module_mismatch")
    draw = module["draw"]
    require(all(type(draw[k]) is int and draw[k] == v for k, v in identity.items()) and
            draw["index_width"] in (2, 4) and draw["instance_count"] > 0 and
            0 <= draw["base_vertex"] <= draw["minimum_vertex"] <= draw["maximum_vertex"] <= 0xffffffff,
            "indexed_draw_mismatch")
    for binding in module["bindings"]:
        kind = binding["kind"]
        require((kind, binding["role"]) in ((1, 0), (4, 1), (6, 2)) and binding["set"] == 0,
                "unsupported_indexed_binding")
        words = binding["guest_descriptor"]
        stride = 8 if kind == 4 else 4
        require(0 < binding["count"] <= 128 and len(words) == stride * binding["count"] and
                all(any(words[i:i+stride]) for i in range(0, len(words), stride)), "invalid_indexed_descriptor")
        if kind == 1:
            require(all(binding[k] == [False] * binding["count"] for k in ("buffer_written", "buffer_atomic"))
                    and all(words[i] or words[i+1] & 0xffff for i in range(0, len(words), 4)),
                    "invalid_indexed_storage")


def translation_cache(root, args):
    """Only validated SPIR-V to MSL/ABI translations cross job boundaries."""
    require(root.is_absolute(), "invalid_indexed_translation_cache")
    identity = [CROSS_REVISION, sha(Path(__file__).read_bytes()),
                sha(Path(__file__).with_name("stage_compiler.py").read_bytes()),
                sha(Path(args.translate_stage).read_bytes()), sha(Path(args.spirv_val).read_bytes())]
    return ArtifactCache.from_namespace(root, sha(encode(identity)))


class WindowTranslations:
    """Process-local only. The validator, translator, flags and revision are fixed for this job."""
    def __init__(self, args):
        require(run(args.translate_stage, "--revision") == CROSS_REVISION, "wrong_spirv_cross_revision")
        self.validator_version = run(args.spirv_val, "--version")
        self.tools = args.spirv_val, args.translate_stage
        self.remaining = 4 * 1024 * 1024
        self.stages = {}

    def remember(self, key, source, abi, digest):
        size = len(key[1]) + len(source) + len(abi)
        if key not in self.stages and size <= self.remaining:
            self.stages[key] = (source, abi, digest)
            self.remaining -= size


def build_pair(args, snapshot, pair, identity, context=None, translations=None):
    command = [args.first_draw, "--indexed-pair", snapshot, str(identity["ordinal"]), pair]
    terminal = getattr(args, "terminal", None)
    if terminal is not None:
        require(context is None and terminal.stat().st_size == 56, "invalid_indexed_compiler_tail")
        command[1] = "--indexed-tail"
        command.append(terminal)
    if context is not None:
        command[1] = "--indexed-window"
        command.append(context)
    subprocess.run(command, check=True, env=dict(os.environ, ANYPS5_NO_SHADER_CACHE="1"))
    require(pair.is_dir() and not pair.is_symlink(), "invalid_pair_directory")
    manifest = {}

    def artifact(path):
        require(not path.is_symlink() and path.is_file(), "invalid_indexed_artifact")
        data = path.read_bytes()
        require(data, "invalid_indexed_artifact")
        manifest[path.name] = sha(data)
        return data

    store = getattr(args, "store", None)
    pending = []
    reusable = []
    vertex_draw = None
    offset = identity["packet_word_offset"]
    for stage in STAGES:
        with stage_context(stage, offset):
            spv = pair / (stage + ".spv")
            module = json.loads(artifact(spv.with_suffix(".json")))
            binary = artifact(spv)
            check_module(module, stage, identity, args.sha256, binary)
            if stage == "fragment":
                require(module["draw"] == vertex_draw, "indexed_pair_mismatch")
            metal, abi = spv.with_suffix(".metal"), spv.with_suffix(".abi.json")
            key = (stage, binary)
            cached = translations.stages.get(key) if translations is not None else None
            if cached is None:
                original = validate_module(spv, stage, args.spirv_val, expected=sha(binary))
                version = translations.validator_version if translations else run(args.spirv_val, "--version")
                flags = ["--inline-precise", "--scalar-regions"]
                outputs = {"msl": metal, "abi": abi}
                require(not any(os.path.lexists(path) for path in outputs.values()), "unexpected_indexed_artifacts")
                with tempfile.TemporaryDirectory(dir=pair.parent) as scratch:
                    effective = original
                    if stage == "vertex":
                        effective = lower_indexed_vertex(original, args.translate_stage, args.spirv_val,
                                                         Path(scratch) / "vertex.spv", offset)
                    digest = effective.digest
                    inputs = [stage, flags, original.digest, digest]
                    restored = store and store.restore(inputs, outputs)
                    reflection = translate_stage(effective, args.translate_stage, metal, abi, flags,
                                                 indexed=True, restored=restored,
                                                 original_digest=original.digest)
                    if restored:
                        require(reflection["validator_version"] == version, "validator_version_mismatch")
                    else:
                        reflection["validator_version"] = version
                        abi.write_bytes(encode(reflection))
                        if store is not None:
                            pending.append((inputs, outputs))
            else:
                # Never copy draw identity or producer reflection.
                with metal.open("xb") as source, abi.open("xb") as interface:
                    source.write(cached[0])
                    interface.write(cached[1])
                digest = cached[2]
            require(spv.read_bytes() == binary, "indexed_spirv_changed")
            source, interface = artifact(metal), artifact(abi)
            msl = source.decode()
            if cached is not None:
                reflection = verify_stage(stage, json.loads(interface), msl, digest)
            else:
                require(sha(source) == reflection["msl_sha256"] and json.loads(interface) == reflection,
                        "indexed_translation_changed")
            check_reflection(stage, reflection, module)
            if translations is not None:
                reusable.append((key, source, interface, digest))
            if stage == "vertex":
                vertex_draw = module["draw"]
                vertex = reflection
            else:
                check_varyings(vertex, reflection, module["fragment_parameters"])
                check_exports(module["color_exports"], reflection, msl)
    require({p.name for p in pair.iterdir()} == ARTIFACTS, "unexpected_indexed_artifacts")
    for name, digest in manifest.items():
        path = pair / name
        require(not path.is_symlink() and path.is_file() and sha(path.read_bytes()) == digest,
                "indexed_artifact_changed")
    # Publish only after both stages, varyings and exports have been checked.
    for entry in reusable:
        translations.remember(*entry)
    for inputs, outputs in pending:
        store.store(inputs, outputs)
    # Pin the exact bytes produced from the checked artifacts, never a file in the published pack.
    encoded = (json.dumps(manifest, sort_keys=True) + "\n").encode()
    (pair / "manifest.json").write_bytes(encoded)
    return bytes.fromhex(sha(encoded))


def pack(args, translations=None):
    require(not os.path.lexists(args.output), "output_exists")
    with args.capture.open("rb") as stream:
        data = stream.read(4 * 1024 * 1024 + 1)
    digest = sha(data)
    require(digest == args.sha256, "capture_digest_mismatch")
    context = getattr(args, "window", None)
    terminal = getattr(args, "terminal", None)
    if terminal is not None:
        with terminal.open("rb") as stream:
            link = stream.read(57)
        require(context is None and len(link) == 56 and sha(link) == getattr(args, "terminal_sha256", None),
                "invalid_indexed_compiler_tail")
    draws = identities(data, window=context is not None)
    if context is not None:
        require(args.receipt_fd is not None and 56 <= context.stat().st_size <= 56 + 3*4096*8,
                "invalid_indexed_context")
        wire = context.read_bytes()
        magic, ordinal, offset = struct.unpack_from("<4sII", wire)
        require(magic == b"ICW1" and sha(wire) == args.window_sha256 and ordinal < len(draws)
                and draws[ordinal]["packet_word_offset"] == offset, "indexed_window_mismatch")
        draws = [draws[ordinal]]
        receipt = bytearray(struct.pack("<4s32s32s", b"IPW1", bytes.fromhex(digest),
                                        bytes.fromhex(args.window_sha256)))
    else:
        require(getattr(args, "window_sha256", None) is None, "missing_indexed_context")
        receipt = bytearray(struct.pack("<4s32sI", b"IPN1", bytes.fromhex(digest), len(draws)))
    if translations is None:
        require(run(args.translate_stage, "--revision") == CROSS_REVISION, "wrong_spirv_cross_revision")
    else:
        require(context is not None and translations.tools == (args.spirv_val, args.translate_stage),
                "indexed_window_tools_changed")
    with tempfile.TemporaryDirectory(dir=args.output.parent) as tmp:
        snapshot = Path(tmp) / "frame.ps5s"
        snapshot.write_bytes(data)
        snapshot.chmod(0o400)
        if terminal is not None:
            # Every ordinal must compile with the same original jump packet.
            args = argparse.Namespace(**vars(args))
            args.terminal = Path(tmp) / "terminal.bin"
            args.terminal.write_bytes(link)
            args.terminal.chmod(0o400)
        if context is not None:
            context = Path(tmp) / "context"
            context.write_bytes(wire)
            context.chmod(0o400)
        result = Path(tmp) / "result"
        result.mkdir(mode=0o700)
        for draw in draws:
            pin = build_pair(args, snapshot, result / f"pair{draw['ordinal']}", draw, context, translations)
            receipt.extend(struct.pack("<II32s", draw["ordinal"], draw["packet_word_offset"], pin))
        if context is not None:
            require(context.read_bytes() == wire, "indexed_context_changed")
        if terminal is not None:
            require(args.terminal.read_bytes() == link, "indexed_link_changed")
        require(snapshot.read_bytes() == data, "indexed_snapshot_changed")
        require(not os.path.lexists(args.output), "output_exists")
        result.rename(args.output)
    return bytes(receipt)


def stream_windows(args, pipe):
    require(args.window is not None and stat.S_ISSOCK(os.fstat(4).st_mode), "invalid_window_channel")
    os.set_inheritable(4, False)
    translations = WindowTranslations(args)
    with os.fdopen(4, "rb") as requests:
        for i in range(args.window_count):
            if i:
                # Host has imported the preceding receipt and replaced the two inputs.
                hashes = requests.read(64)
                require(len(hashes) == 64, "truncated_window_request")
                args.sha256, args.window_sha256 = hashes[:32].hex(), hashes[32:].hex()
            receipt = pack(args, translations)
            ordinal, offset = struct.unpack_from("<II", receipt, 68)
            if i:
                require(ordinal == previous + 1 and offset > last, "unordered_indexed_window")
            previous, last = ordinal, offset
            pipe.write(receipt)
            pipe.flush()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--terminal", type=Path)
    parser.add_argument("--terminal-sha256")
    parser.add_argument("--window", type=Path)
    parser.add_argument("--window-sha256")
    parser.add_argument("--window-count", type=int, default=1)
    parser.add_argument("--translation-cache", type=Path)
    parser.add_argument("--receipt-fd", type=int, help="inherited compiler pipe for ordered manifest pins")
    for flag in ("--first-draw", "--spirv-val", "--translate-stage"):
        parser.add_argument(flag, required=True, type=Path)
    try:
        args = parser.parse_args()
        require(1 <= args.window_count <= 256, "invalid_window_count")
        if args.translation_cache is not None:
            args.store = translation_cache(args.translation_cache, args)
        if args.receipt_fd is None:
            require(args.window_count == 1, "missing_window_channel")
            pack(args)
        else:
            fd = args.receipt_fd
            require(fd >= 3 and stat.S_ISFIFO(os.fstat(fd).st_mode), "invalid_indexed_receipt_pipe")
            os.set_inheritable(fd, False)
            with os.fdopen(fd, "wb") as pipe:
                if args.window_count == 1:
                    pipe.write(pack(args))
                else:
                    stream_windows(args, pipe)
            if args.translation_cache is not None:
                with (args.output.parent / "translations").open("x") as counts:
                    print(args.store.hits, args.store.misses, file=counts)
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"indexed_pack: {error}\n")
