#!/usr/bin/env python3
"""Prove one pinned-compiler storage-view pattern without changing a frame manifest."""
import argparse
from collections import defaultdict
import json
from pathlib import Path
import re
import struct
import subprocess

from frame_manifest import PRODUCER_REVISION, capture_draws, capture_segments, require, sha


def module_bounds(text, set_number, binding_number, array_element, array_count):
    definitions = {}
    uses = defaultdict(list)
    incoming = defaultdict(list)
    decorations = defaultdict(list)
    block = None
    metadata = {"OpName", "OpDecorate", "OpEntryPoint"}
    for line in text.splitlines():
        tokens = re.findall(r'"(?:[^"\\]|\\.)*"|[^\s]+', line)
        if not tokens or tokens[0].startswith(";"):
            continue
        result = None
        if len(tokens) > 2 and tokens[1] == "=":
            result, tokens = tokens[0], tokens[2:]
        op, *args = tokens
        if op == "OpLabel":
            block = result
        if op == "OpFunctionEnd":
            block = None
        if result:
            definitions[result] = (op, args, block)
        for at, value in enumerate(args):
            if value.startswith("%") and op not in metadata:
                uses[value].append((op, result, at, args, block))
        if op in {"OpDecorate", "OpMemberDecorate"}:
            decorations[args[0]].append(tuple(args[1:]))
        if op == "OpBranch":
            incoming[args[0]].append(None)
        if op == "OpBranchConditional":
            incoming[args[1]].append(args[0])
            incoming[args[2]].append(None)
        if op == "OpSwitch":
            for label in [args[1], *args[3::2]]:
                incoming[label].append(None)
        require(op != "OpCapability" or args[0] not in {
            "VariablePointers", "VariablePointersStorageBuffer", "PhysicalStorageBufferAddresses"
        }, "unsupported_pointer_capability")
        require(op not in {"OpDecorationGroup", "OpGroupDecorate", "OpGroupMemberDecorate"},
                "unsupported_grouped_decoration")

    def operands(ident, expected):
        op, args, _ = definitions[ident]
        require(op == expected, f"expected_{expected}")
        return args

    def constant(ident):
        ty, value = operands(ident, "OpConstant")
        require(operands(ty, "OpTypeInt") == ["32", "0"], "non_uint_constant")
        return int(value, 0)

    roots = [
        ident for ident, ds in decorations.items()
        if ("DescriptorSet", str(set_number)) in ds and ("Binding", str(binding_number)) in ds
    ]
    require(len(roots) == 1, "storage_binding_not_unique")
    root = roots[0]
    ptr, storage = operands(root, "OpVariable")
    pointer_storage, array = operands(ptr, "OpTypePointer")
    require(storage == pointer_storage == "StorageBuffer", "unexpected_storage_class")
    struct_id, array_size = operands(array, "OpTypeArray")
    require(constant(array_size) == array_count, "descriptor_array_count_mismatch")
    member, = operands(struct_id, "OpTypeStruct")
    uint, = operands(member, "OpTypeRuntimeArray")
    require(("Block",) in decorations[struct_id] and ("0", "Offset", "0") in decorations[struct_id]
            and ("ArrayStride", "4") in decorations[member]
            and operands(uint, "OpTypeInt") == ["32", "0"], "unsupported_storage_layout")

    def has_guard(condition, index, handle):
        todo = [condition]
        seen = set()
        while todo:
            ident = todo.pop()
            if ident in seen:
                continue
            seen.add(ident)
            op, args, _ = definitions[ident]
            if op == "OpLogicalAnd":
                todo.extend(args[1:])
            if op == "OpULessThan" and args[1] == index:
                rhs, length, _ = definitions[args[2]]
                if rhs == "OpArrayLength" and length[1:] == [handle, "0"]:
                    return True
        return False

    guarded_loads = 0
    for op, handle, at, args, _ in uses[root]:
        require(op == "OpAccessChain" and at == 1 and len(args) == 3,
                "descriptor_array_pointer_escape")
        require(operands(args[0], "OpTypePointer") == ["StorageBuffer", struct_id],
                "unexpected_descriptor_pointer_type")
        index = constant(args[2])
        require(0 <= index < array_count, "descriptor_element_out_of_bounds")
        if index != array_element:
            continue
        for load_op, ptr_id, ptr_at, ptr_args, ptr_block in uses[handle]:
            if load_op == "OpArrayLength" and ptr_at == 1 and ptr_args[2:] == ["0"]:
                continue
            require(load_op == "OpAccessChain" and ptr_at == 1 and len(ptr_args) == 4
                    and constant(ptr_args[2]) == 0, "descriptor_element_pointer_escape")
            require(operands(ptr_args[0], "OpTypePointer") == ["StorageBuffer", uint],
                    "non_dword_storage_pointer")
            preds = incoming[ptr_block]
            require(len(preds) == 1 and preds[0] and has_guard(preds[0], ptr_args[3], handle),
                    "storage_access_without_matching_true_guard")
            for read_op, _, read_at, read_args, read_block in uses[ptr_id]:
                require(read_op == "OpLoad" and read_at == 1 and read_args[0] == uint
                        and read_block == ptr_block, "storage_word_pointer_escape")
                guarded_loads += 1
    require(guarded_loads > 0, "no_guarded_storage_loads")
    return guarded_loads


def capture_resources(data):
    _, segments = capture_segments(data)
    ranges = [(base, base + len(blob), i >= 3) for i, (base, blob) in enumerate(segments) if blob]
    end = 0
    for lo, hi, _ in sorted(ranges):
        require(lo >= end and hi <= 1 << 48, "capture_range_conflict")
        end = hi
    return [(lo, hi) for lo, hi, resource in ranges if resource]


def artifact(directory, name):
    require(Path(name).name == name, "invalid_artifact_path")
    return directory / name


def check_live_view(capture, offset, reflection, binding, index, size):
    """Match the narrower ABI accepted by the live storage proof importer."""
    words = binding["guest_descriptor"][4 * index:4 * index + 4]
    require(reflection["runtime_abi_version"] == 14 and reflection["push_constant_offset_bytes"] == 0
            and (binding["set"], binding["binding"]) == (0, 65) and binding["count"] <= 2
            and len(binding["buffer_extent"]) == binding["count"] and binding["buffer_extent"][index] <= size
            and not any(binding["buffer_written"]) and not any(binding["buffer_atomic"])
            and words[1] >> 16 == 16 and words[3] == 0, "unsupported_live_storage_view")

    # Only a direct, active fragment descriptor at this packet is eligible.
    # The compiler strips the format word from the reflected buffer view.
    users = []

    def observe(cursor, sh):
        if cursor == offset:
            control = sh.get(0x0b, 0)
            count = ((control >> 1) & 31) | ((control >> 22) & 32)
            require(count <= 32, "unsupported_fragment_user_count")
            users.extend(sh.get(0x0c + i) for i in range(count))

    capture_draws(capture, on_draw=observe)
    require(any(users[i:i + 4] == words[:3] + [0x4dfac] for i in range(0, len(users), 4)),
            "live_storage_descriptor_mismatch")


def prove(args, *, live=False):
    manifest_bytes = args.manifest.read_bytes()
    manifest = json.loads(manifest_bytes)
    capture = args.capture.read_bytes()
    capture_hash = sha(capture)
    require(manifest["version"] == 1 and manifest["spirv_target"] == "vulkan1.1"
            and manifest["compiler_revision"] == PRODUCER_REVISION,
            "unsupported_ordered_manifest")
    require(manifest["capture_sha256"] == capture_hash, "capture_digest_mismatch")
    snapshots = capture_resources(capture)
    rows = [d for d in manifest["draws"] if d["packet_word_offset"] == args.packet_word]
    require(len(rows) == 1, "draw_not_unique")
    draw, = rows
    entries = draw["missing_or_unsupported_inputs"]
    require(draw["status"] == "blocked_inputs" and len(entries) == 1 and entries[0]["bytes"] == 0
            and entries[0]["stage"] == "fragment_static_buffer"
            and entries[0]["reason"] == "unbounded_buffer_read", "unsupported_draw_diagnostic")
    stage = draw["fragment"]
    directory = args.manifest.parent
    module = artifact(directory, stage["module"])
    module_bytes = module.read_bytes()
    module_hash = sha(module_bytes)
    require(module_hash == stage["module_sha256"], "spirv_digest_mismatch")
    sidecar_path = artifact(directory, stage["reflection"])
    sidecar_bytes = sidecar_path.read_bytes()
    reflection = json.loads(sidecar_bytes)
    require(reflection["version"] == 2 and reflection["stage"] == "fragment"
            and reflection["spirv_sha256"] == module_hash and reflection["capture_sha256"] == capture_hash
            and reflection["guest_entry"] == stage["guest_entry"] and reflection["entry_point"] == "main"
            and len(module_bytes) == 4 * reflection["spirv_words"]
            and reflection["draw"] == {
                "queue": manifest["queue"], "sequence": manifest["sequence"],
                **{key: draw[key] for key in ("packet_word_offset", "first_vertex", "vertex_count")},
            }, "reflection_identity_mismatch")
    require(reflection["bda_abi_version"] == 0, "unsupported_physical_address_abi")

    candidates = []
    for binding in reflection["bindings"]:
        if binding["role"] != 0:
            continue
        count, words = binding["count"], binding["guest_descriptor"]
        require(binding["kind"] == 1 and len(words) == 4 * count
                and all(len(binding[key]) == count for key in (
                    "buffer_read", "buffer_written", "buffer_atomic", "buffer_read_bound")),
                "unsupported_guest_storage_metadata")
        for index in range(count):
            if not binding["buffer_read"][index] or binding["buffer_read_bound"][index] != 0:
                continue
            candidates.append((binding, index))
    require(len(candidates) == 1, "dynamic_element_not_unique")
    binding, index = candidates[0]
    require(not binding["buffer_written"][index] and not binding["buffer_atomic"][index],
            "dynamic_storage_not_read_only")
    words = binding["guest_descriptor"][4 * index:4 * index + 4]
    address = (words[0] | words[1] << 32) & ((1 << 48) - 1)
    stride, count = words[1] >> 16, words[2]
    # Pinned ShaderBufferResource::GetSize, for its ordinary unswizzled
    # type-0 strided view. Other descriptor forms need separate handling.
    size = stride * count
    require(0 < stride < 0x4000 and words[3] >> 30 == 0 and address
            and address % 4 == 0 and size > 0 and size % 4 == 0
            and entries[0]["guest_address"] == address, "unsupported_dynamic_storage_view")
    require(sum(lo <= address and address + size <= hi for lo, hi in snapshots) == 1,
            "dynamic_storage_view_not_captured")
    push_index = reflection["memory_offset_dword"] * 4 + index
    require(0 <= push_index < len(reflection["push_constants"])
            and reflection["push_constants"][push_index] == 0, "unsupported_storage_push_offset")
    if live:
        check_live_view(capture, args.packet_word, reflection, binding, index, size)

    subprocess.run([args.spirv_val, "--target-env", "vulkan1.1", "-"], input=module_bytes, check=True)
    text = subprocess.run([args.spirv_dis, "--raw-id", "--no-header", "-"], input=module_bytes,
                          check=True, stdout=subprocess.PIPE).stdout.decode()
    loads = module_bounds(text, binding["set"], binding["binding"], index, binding["count"])
    return {
        "version": 1, "capture_sha256": capture_hash, "manifest_sha256": sha(manifest_bytes),
        "spirv_sha256": module_hash, "reflection_sha256": sha(sidecar_bytes),
        "draw": reflection["draw"], "stage": "fragment", "set": binding["set"],
        "binding": binding["binding"], "array_element": index,
        "range_bytes": size, "stride_bytes": stride, "length_member": 0,
        "dword_count": size // 4, "guarded_loads": loads,
        "requires_exact_host_buffer_size": True,
    }


def prepare_proof(capture, manifest, pack, spirv_val, spirv_dis, *, projected):
    """Prove the one blocked packet the live importer can consume after build_verified."""
    rows = json.loads(manifest.read_bytes())["draws"]
    blocked = [row for row in rows if row["status"] != "available"]
    if not blocked:
        return None
    require(not projected, "projection_requires_full_capture")
    require(len(blocked) == 1, "multiple_blocked_draws")
    draw, = blocked
    args = argparse.Namespace(capture=capture, manifest=manifest, packet_word=draw["packet_word_offset"],
                              spirv_val=spirv_val, spirv_dis=spirv_dis)
    proof = prove(args, live=True)
    packed = json.loads(pack.read_bytes())
    row = packed["draws"][draw["ordinal"] - 1]
    fragment = row["fragment"]
    require(proof["capture_sha256"] == packed["capture_sha256"]
            and proof["manifest_sha256"] == packed["source_frame_sha256"]
            and proof["spirv_sha256"] == fragment["module_sha256"]
            and proof["reflection_sha256"] == fragment["reflection_sha256"]
            and proof["draw"] == dict(queue=packed["queue"], sequence=packed["sequence"],
                                      packet_word_offset=row["packet_word_offset"],
                                      first_vertex=row["first_vertex"], vertex_count=row["vertex_count"]),
            "storage_proof_pack_mismatch")
    require("translated_spirv_path" not in fragment and "translated_spirv_sha256" not in fragment,
            "storage_proof_requires_original_module")
    abi = fragment["binding_remap"]
    table = abi["buffer_size_table"]
    require(table and table["metal_index"] == 25 and any(
        res["set"] == proof["set"] and res["binding"] == proof["binding"] and res["needs_byte_size"]
        and res["element_indices"][proof["array_element"]] in table["uint_indices"]
        for res in abi["resources"]), "storage_proof_size_binding_mismatch")
    return proof


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--packet-word", required=True, type=int)
    parser.add_argument("--spirv-val", default="spirv-val")
    parser.add_argument("--spirv-dis", default="spirv-dis")
    args = parser.parse_args()
    try:
        proof = prove(args)
        with args.output.open("x") as out:
            json.dump(proof, out, indent=2)
            out.write("\n")
    except (OSError, ValueError, KeyError, IndexError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"dynamic storage proof rejected: {error}\n")


if __name__ == "__main__":
    main()
