"""Validated graphics stage translation shared by ordered and indexed packs."""

import base64
import json
from pathlib import Path
import re
import subprocess

from barycentric import FRAGMENT_TOKEN, VERTEX_TOKEN
from frame_manifest import PRODUCER_REVISION, require, sha, validate_module
from metal_regions import optimize as optimize_regions

CROSS_REVISION = "d8e3e2b141b8c8a167b2e3984736a6baacff316c"
METAL_STANDARD = "macos-metal2.3"
STAGES = ("vertex", "fragment")
METAL_KIND = {"storage_buffer": ("buffer", 1), "uniform_buffer": ("buffer", 0),
              "sampled_image": ("texture", 4), "sampler": ("sampler", 6)}


def run(tool, *args):
    result = subprocess.run([tool, *args], capture_output=True, text=True, errors="replace")
    if result.returncode:
        message = next(iter(result.stderr.splitlines()), "no diagnostic")
        raise ValueError(f"{Path(tool).name}: {message}")
    return result.stdout.strip() or result.stderr.strip()


def push_dwords(push, msl):
    """Accept direct dword reads and forwarding of the same generated push reference."""
    variable, member = re.escape(push["variable"]), re.escape(push["member"])
    block = re.escape(push["struct_type"])
    declarations = rf"\bconstant\s+{block}\s*&\s*{variable}\b"
    structure = rf"\bstruct\s+{block}\b"
    without_declarations = re.sub(declarations + "|" + structure, "", msl)
    require(not re.search(rf"\b{block}\b", without_declarations), "unmodeled_push_struct_use")
    value = re.compile(rf"\b{variable}\b")
    member_read = re.compile(rf"\b{variable}\.{member}\[([^\]]+)\]")
    dwords = set()
    for use in value.finditer(without_declarations):
        read = member_read.match(without_declarations, use.start())
        if read:
            index = read[1]
            require(re.fullmatch(r"[0-9]+u?", index), "unsupported_dynamic_push_constant_access")
            dwords.add(int(index.rstrip("u")))
            continue
        # SPIRV-Cross forwards the same global argument to generated helpers.
        # All declarations of its structure type were checked above.
        before = without_declarations[:use.start()].rstrip()
        after = without_declarations[use.end():].lstrip()
        require(before.endswith(("(", ",")) and after.startswith((",", ")")), "unmodeled_push_constant_access")
    require(not dwords or max(dwords) < push["dwords"], "push_constant_access_outside_declared_range")
    return sorted(dwords)


def check_msl_varyings(abi, msl):
    """Cross-check emitted user varyings with their SPIR-V declarations."""
    vertex = abi["entry_point"] == "vertex_main"
    expected = abi["outputs"] if vertex else abi["inputs"]
    emitted = {}
    for typename, loc, attribute in re.findall(
        r"\b(\w+)\s+\w+\s+\[\[user\(locn([0-9]+)\)(?:,\s*([a-z_]+))?\]\]", msl
    ):
        location = int(loc)
        require(location not in emitted, "duplicate_metal_varying_location")
        emitted[location] = typename, attribute or "center_perspective"
    require(set(emitted) == {item["location"] for item in expected}, "metal_varying_locations_disagree")
    for item in expected:
        base_types = {(32, "float"): "float", (16, "float"): "half", (32, "int"): "int",
                      (32, "uint"): "uint", (16, "int"): "short", (16, "uint"): "ushort"}
        base = base_types.get((item["width"], item["scalar"]))
        require(base is not None, "unsupported_metal_varying_scalar")
        typename = base + (str(item["components"]) if item["components"] > 1 else "")
        interpolation = "center_perspective"
        if not vertex:
            require(not item["per_vertex"], "unsupported_per_vertex_fragment_parameter")
            sampling = "sample" if item["sample"] else "centroid" if item["centroid"] else "center"
            mode = "no_perspective" if item["no_perspective"] else "perspective"
            interpolation = "flat" if item["flat"] else f"{sampling}_{mode}"
        require(emitted[item["location"]] == (typename, interpolation),
                f"metal_varying_type_or_interpolation_disagrees_at_{item['location']}")
        item["metal_interpolation"] = interpolation


def stage_abi(abi, msl):
    """Check the generated signature and derive the discrete Metal upload ABI."""
    expected = {"buffer": set(), "texture": set(), "sampler": set()}
    signatures = {kind: set() for kind in expected}
    size_indices = []
    for resource in abi["resources"]:
        namespace, _ = METAL_KIND[resource["type"]]
        base, count = resource["metal_index"], resource["count"]
        slots = set(range(base, base + count))
        require(count > 0 and not slots & expected[namespace], "overlapping_metal_resource_slots")
        expected[namespace].update(slots)
        signatures[namespace].update(slots if namespace == "buffer" else {base})
        resource["metal_namespace"] = namespace
        resource["element_indices"] = sorted(slots)
        if resource["needs_byte_size"]:
            require(resource["type"] == "storage_buffer", "unexpected_size_table_resource")
            size_indices.extend(sorted(slots))

    table = abi["buffer_size_table_index"]
    require((table is None) == (not size_indices), "size_table_declaration_mismatch")
    if table is not None:
        require(table not in expected["buffer"], "size_table_slot_collision")
        expected["buffer"].add(table)
        signatures["buffer"].add(table)
        abi["buffer_size_table"] = {"metal_index": table, "uint_indices": sorted(size_indices),
                                    "minimum_bytes": 4 * (max(size_indices) + 1),
                                    "value": "visible_buffer_byte_length_after_binding_offset"}
    else:
        abi["buffer_size_table"] = None

    push = abi["push_constant"]
    if push is not None:
        index = push["metal_index"]
        require(index not in expected["buffer"], "push_constant_slot_collision")
        expected["buffer"].add(index)
        signatures["buffer"].add(index)
        require(push["declared_bytes"] == 4 * push["dwords"], "invalid_push_constant_stride")
        active = push_dwords(push, msl)
        push["active_dwords"] = active
        push["required_payload_bytes"] = (max(active, default=-1) + 1) * 4

    emitted = {kind: {int(i) for i in re.findall(rf"\[\[{kind}\(([0-9]+)\)\]\]", msl)}
               for kind in signatures}
    require(emitted == signatures, "unmodeled_metal_resource_signature")
    abi["function_constant_indices"] = sorted({int(i) for i in re.findall(
        r"\[\[function_constant\(([0-9]+)\)\]\]", msl)})
    abi["occupied_buffer_indices"] = sorted(expected["buffer"])
    check_msl_varyings(abi, msl)
    return abi


def check_reflection(stage, abi, reflection, lowering=None):
    expected = {(b["set"], b["binding"]): (b["kind"], b["count"], b) for b in reflection["bindings"]}
    require(len(expected) == len(reflection["bindings"]), "duplicate_reflected_descriptor_binding")
    for resource in abi["resources"]:
        key = resource["set"], resource["binding"]
        info = expected.pop(key, None)
        require(info is not None, "missing_producer_descriptor")
        kind, count, binding = info
        require(kind == METAL_KIND[resource["type"]][1] and count == resource["count"],
                "descriptor_layout_disagrees_with_producer")
        if resource["type"] == "sampled_image":
            # A layered texture occupies one Metal slot per descriptor.
            # SPIR-V descriptor count and image dimensionality are independent.
            shape = binding.get("image_shape")
            require(type(shape) is int and (
                (shape == 1 and resource.get("shape") == "2d") or
                (shape == 2 and stage == "fragment" and resource.get("shape") == "2d_array"
                 and resource.get("sample_scalar") == "float")),
                "descriptor_image_shape_disagrees_with_producer")
    require(not expected, "producer_descriptor_is_not_in_metal_abi")
    push = abi["push_constant"]
    size = len(reflection["push_constants"])
    if push is not None:
        require(reflection["push_constant_offset_bytes"] == 0 and
                push["required_payload_bytes"] <= size <= push["declared_bytes"],
                "push_payload_does_not_cover_metal_abi")
    spec_ids = {item["id"] for item in reflection["specialization"]}
    require(set(abi["function_constant_indices"]) <= spec_ids, "unbound_metal_function_constant")
    if stage == "vertex":
        emitted = {item["location"]: item["components"] for item in abi["inputs"]}
        provided = {item["location"]: item["components"] for item in reflection["vertex_inputs"]}
        require(emitted == provided, "metal_vertex_inputs_disagree_with_producer")
        locations = set(reflection["parameter_exports"])
        if lowering is not None:
            locations.add(lowering["location"])
        require({item["location"] for item in abi["outputs"]} == locations,
                "metal_vertex_outputs_disagree_with_producer")


def check_varyings(vertex, fragment, guest_parameters, lowering=None):
    outputs = {io["location"]: io for io in vertex["outputs"]}
    inputs = {io["location"]: io for io in fragment["inputs"]}
    guest_locations = set()
    for param in guest_parameters:
        location = param["location"]
        origin = param["source_location"]
        require(location not in guest_locations and location == origin and not param["custom"],
                f"unmodeled_guest_parameter_mapping_location_{location}")
        guest_locations.add(location)
        source, target = outputs.get(origin), inputs.get(location)
        require(source is not None and target is not None, f"missing_guest_stage_varying_location_{location}")
        require(all(source[k] == target[k] for k in ("scalar", "width", "components")),
                f"incompatible_stage_varying_location_{location}")
        require(target["flat"] == param["flat"] and target["per_vertex"] == param["per_vertex"],
                f"incompatible_guest_interpolation_location_{location}")
    for location in sorted(inputs.keys() - guest_locations):
        name = inputs[location]["name"]
        if lowering is not None and location == lowering["location"] and name == FRAGMENT_TOKEN:
            source, target = outputs.get(location), inputs[location]
            require(source is not None and source["name"] == VERTEX_TOKEN and
                    all(io["components"] == 3 and io["scalar"] == "float" and io["width"] == 32 and
                        io["metal_interpolation"] == "center_perspective" and not io["per_vertex"]
                        for io in (source, target)), "invalid_generated_barycentric_linkage")
            continue
        if name in {FRAGMENT_TOKEN, "gl_BaryCoordNoPerspKHR", "gl_BarycentricReciprocalW"}:
            raise ValueError(f"missing_emulated_barycentric_producer_location_{location}")
        raise ValueError(f"unproved_fragment_stage_input_location_{location}")
    if lowering is not None:
        require(lowering["location"] in inputs.keys() - guest_locations, "missing_generated_barycentric_input")


def constant_storage_address_space(msl, abi):
    # Match the synthetic structure types introduced by the pinned compiler
    # at discrete storage-buffer slots. Rewrite their derived pointers and
    # references as well. Metal rejects any attempted write to these buffers.
    indices = set()
    for resource in abi["resources"]:
        if resource["type"] == "storage_buffer":
            indices.update(range(resource["metal_index"], resource["metal_index"] + resource["count"]))
    signature = re.compile(r"\bdevice (_\d+)[*&] \w+ \[\[buffer\((\d+)\)\]\]")
    arguments = signature.findall(msl)
    structures = {name for name, index in arguments if int(index) in indices}
    # Derived pointers only carry the type. Never promote a type shared
    # with an argument outside the proven set of slots.
    structures -= {name for name, index in arguments if int(index) not in indices}
    return re.sub(r"\bdevice (?=(_\d+)[*&])",
                  lambda match: "constant " if match.group(1) in structures else match.group(), msl)


def lower_indexed_vertex(module, helper, validator, output, offset=None):
    require(module.stage == "vertex", "wrong_indexed_stage")
    require(sha(module.path.read_bytes()) == module.digest, "validated_module_changed")
    run(helper, "--lower-indexed", module.path, output)
    if sha(output.read_bytes()) == module.digest:
        return module
    return validate_module(output, "vertex", validator, offset)


def translate_stage(module, helper, metal, abi, flags, *, indexed=False,
                    constant_storage=False, restored=False, original_digest=None):
    """Consume a validated module. Recheck cached code before per-draw reflection."""
    stage = module.stage
    mode = "lowered-indexed-vertex" if indexed and stage == "vertex" else stage
    require(sha(module.path.read_bytes()) == module.digest, "validated_module_changed")
    if not restored:
        run(helper, module.path, mode, metal, abi, *flags)
    require(sha(module.path.read_bytes()) == module.digest, "translated_module_changed")
    source = metal.read_text()
    bindings = json.loads(abi.read_bytes())
    if not restored:
        original = source
        if constant_storage:
            source = constant_storage_address_space(source, bindings)
        if not indexed and stage == "fragment" and "--scalar-regions" in flags:
            source = optimize_regions(source)
        if source != original:
            metal.write_text(source)
    remap = verify_stage(stage, bindings, source, module.digest, restored)
    if indexed and original_digest is not None and original_digest != module.digest:
        # Indexed consumers pin eight files, including the original module.
        # Preserve transformed input inside the authenticated stage ABI.
        encoded = base64.b64encode(module.path.read_bytes()).decode("ascii")
        if restored:
            require(remap.get("translated_spirv_base64") == encoded, "cached_indexed_module_mismatch")
        remap["translated_spirv_base64"] = encoded
    return remap


def verify_stage(stage, bindings, source, digest, restored=True):
    entry = stage + "_main"
    require(bindings["entry_point"] == entry and
            re.findall(r"\b(vertex|fragment|kernel)\s+\w+\s+(\w+)\s*\(", source) == [(stage, entry)],
            "wrong_metal_entry_point")
    evidence = dict(translated_spirv_sha256=digest, msl_sha256=sha(source.encode()),
                    spirv_cross_revision=CROSS_REVISION, compiler_revision=PRODUCER_REVISION)
    if restored:
        require(all(bindings.get(key) == value for key, value in evidence.items()),
                "cached_stage_identity_mismatch")
    bindings.update(evidence)
    return stage_abi(bindings, source)
