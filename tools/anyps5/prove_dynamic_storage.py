#!/usr/bin/env python3
"""Prove one pinned-compiler storage-view pattern without changing a frame manifest."""
import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import zlib


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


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
    word = struct.Struct("<I")
    require(len(data) >= 36 and data[:8] == b"PS5S\x01\x00\x00\x00", "unsupported_capture")
    require(zlib.crc32(data[:-4]) == word.unpack_from(data, len(data) - 4)[0], "capture_crc_mismatch")
    count, = word.unpack_from(data, 28)
    offset = 32
    ranges = []
    for n in range(3 + count):
        address, units = struct.unpack_from("<QI", data, offset)
        size = units * 4 if n < 3 else units
        offset += 12 + size
        require(offset <= len(data) - 4, "capture_range_out_of_file")
        if size:
            ranges.append((address, address + size, n >= 3))
    require(offset == len(data) - 4, "capture_extent_mismatch")
    end = 0
    for lo, hi, _ in sorted(ranges):
        require(lo >= end and hi <= 1 << 48, "capture_range_conflict")
        end = hi
    return [(lo, hi) for lo, hi, resource in ranges if resource]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def artifact(directory, name):
    require(Path(name).name == name, "invalid_artifact_path")
    return directory / name


def prove(args):
    manifest_bytes = args.manifest.read_bytes()
    manifest = json.loads(manifest_bytes)
    capture = args.capture.read_bytes()
    capture_hash = sha(capture)
    require(manifest["version"] == 1 and manifest["spirv_target"] == "vulkan1.1"
            and manifest["compiler_revision"] == "7251c7a862859da6026950850db2287ae027ba14",
            "unsupported_ordered_manifest")
    require(manifest["capture_sha256"] == capture_hash, "capture_digest_mismatch")
    snapshots = capture_resources(capture)
    rows = [d for d in manifest["draws"] if d["packet_word_offset"] == args.packet_word]
    require(len(rows) == 1, "draw_not_unique")
    draw, = rows
    entries = draw["missing_or_unsupported_inputs"]
    require(len(entries) == 1 and entries[0]["stage"] == "fragment_static_buffer"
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
    require(push_index < len(reflection["push_constants"])
            and reflection["push_constants"][push_index] == 0, "unsupported_storage_push_offset")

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
