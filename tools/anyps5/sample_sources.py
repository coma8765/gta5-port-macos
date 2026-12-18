"""Audit discrete pixel image bindings against owned direct and SRT descriptors."""

import struct

from frame_manifest import require


def descriptor_elements(binding, width):
    words = binding["guest_descriptor"]
    count = binding["count"]
    require(count > 0 and len(words) == width * count, "incorrect_reflected_descriptor_extent")
    return [tuple(words[i:i + width]) for i in range(0, len(words), width)]


def locations(abi, binding, namespace):
    matches = [r for r in abi["resources"] if
               (r["set"], r["binding"], r["metal_namespace"]) ==
               (binding["set"], binding["binding"], namespace)]
    require(len(matches) == 1, "missing_or_ambiguous_metal_binding")
    indices = matches[0]["element_indices"]
    require(len(indices) == binding["count"] and len(set(indices)) == len(indices),
            "incorrect_metal_binding_extent")
    return indices


def descriptor_sources(users, reflection, abi, image_registers, sampler_registers,
                       table_windows, read_owned):
    """Return descriptor provenance and binding indices for the reflected shader.

    Direct offsets are zero-based pixel user SGPRs. Each table window is
    (root_sgpr, byte_count) for a source established by the caller. The
    read_owned callback must return exactly the bytes from one owned snapshot.
    """
    def direct(registers, count):
        for reg in registers:
            require(0 <= reg <= len(users) - count, "direct_descriptor_outside_stage")
            yield tuple(users[reg:reg + count]), {"source": "direct", "first_sgpr": reg}

    images = list(direct(image_registers, 8))
    samplers = list(direct(sampler_registers, 4))
    for root, count in table_windows:
        require(0 <= root < len(users) - 1 and count > 0 and count % 32 == 0,
                "invalid_descriptor_table_window")
        address = users[root] | users[root + 1] << 32
        require(0 < address < (1 << 48) and address % 8 == 0 and count <= (1 << 48) - address,
                "invalid_descriptor_table_address")
        data = read_owned(address, count)
        require(len(data) == count, "descriptor_table_not_owned")
        for index, words in enumerate(struct.iter_unpack("<8I", data)):
            images.append((words, {"source": "table", "root_sgpr": root, "byte_offset": index * 32}))

    def source(words, candidates):
        matches = [record for candidate, record in candidates if candidate == words]
        require(len(matches) == 1, "unowned_or_ambiguous_reflected_descriptor")
        return matches[0]

    sampler_bindings = [item for item in reflection["bindings"] if item["role"] == 2]
    require(len(sampler_bindings) == 1, "unsupported_sampled_sampler_layout")
    sampler = sampler_bindings[0]
    available_samplers = locations(abi, sampler, "sampler")
    sampler_proofs = [{"element": i, "metal_sampler_index": index, "words": words,
                       **source(words, samplers)}
                      for i, (index, words) in enumerate(zip(available_samplers, descriptor_elements(sampler, 4)))]

    textures = []
    for binding in (item for item in reflection["bindings"] if item["role"] == 1):
        indices = locations(abi, binding, "texture")
        masks = binding["image_samplers"]
        require(len(masks) == len(indices), "missing_reflected_image_sampler_mask")
        for element, (index, words, mask) in enumerate(zip(indices, descriptor_elements(binding, 8), masks)):
            require(0 < mask < 1 << len(available_samplers), "invalid_reflected_image_sampler_mask")
            base = (words[0] << 8) | ((words[1] & 255) << 40)
            null = base == 0
            require(not null or not any(words), "unproved_null_image_descriptor")
            proof = {"source": "null"} if null else source(words, images)
            textures.append({"set": binding["set"], "binding": binding["binding"], "element": element,
                             "metal_texture_index": index, "guest_image_base": base, "words": words,
                             "sampler_indices": [s for j, s in enumerate(available_samplers) if mask & (1 << j)],
                             **proof})
    return {"textures": textures, "samplers": sampler_proofs}
