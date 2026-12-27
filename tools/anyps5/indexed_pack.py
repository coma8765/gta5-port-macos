"""Compile indexed draws and optional compute grids from one verified PS5S capture."""

import argparse
from collections import OrderedDict
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


STAGES = ("vertex", "fragment")
# AnyPS5 7251c7a8 RuntimeAbi::BindingNumber and DescriptorBindingForImage:
# fragment base 65 + sampled float (1) or uint (8) + dimension (2, 3 or 6).
FRAGMENT_IMAGES = (68, 69, 72, 75)
ARTIFACTS = {stage + ext for stage in STAGES for ext in (".json", ".abi.json", ".spv", ".metal")}


def hash_file(sha, path, *, sized=False):
    with path.open("rb") as stream:
        if sized:
            sha.update(os.fstat(stream.fileno()).st_size.to_bytes(8, "little"))
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(chunk)


def digest(path):
    sha = hashlib.sha256()
    hash_file(sha, path)
    return sha.hexdigest()


def capture_digest(frame, ranges):
    if ranges is None:
        return digest(frame)
    sha = hashlib.sha256(b"PS5I1")
    hash_file(sha, frame, sized=True)
    hash_file(sha, ranges, sized=True)
    return sha.hexdigest()


def artifact(path):
    if path.is_symlink() or not path.is_file() or not path.stat().st_size:
        raise ValueError(f"missing or invalid artifact {path.name}")
    return path


class TranslationCache:
    """One serial worker's immutable Metal/ABI outputs, never guest bindings."""

    def __init__(self, max_entries=256, max_bytes=64 << 20):
        self._entries = OrderedDict()
        self._bytes = 0
        self._max_entries = max_entries
        self._max_bytes = max_bytes

    def clear(self):
        self._entries.clear()
        self._bytes = 0

    def restore(self, key, metal, abi):
        if key not in self._entries:
            return False
        self._entries.move_to_end(key)
        for path, data in zip((metal, abi), self._entries[key]):
            with path.open("xb") as out:
                out.write(data)
        return True

    def remember(self, key, metal, abi):
        if key in self._entries or not self._max_entries:
            return
        if metal.stat().st_size + abi.stat().st_size > self._max_bytes:
            return
        data = metal.read_bytes(), abi.read_bytes()
        size = sum(map(len, data))
        if size > self._max_bytes:
            return
        while len(self._entries) >= self._max_entries or self._bytes + size > self._max_bytes:
            _, evicted = self._entries.popitem(last=False)
            self._bytes -= sum(map(len, evicted))
        self._entries[key] = data
        self._bytes += size


def translate(run, args, spv, module, target, flags):
    stage = module["stage"]
    metal, abi = spv.with_suffix(".metal"), spv.with_suffix(".abi.json")
    cache = getattr(args, "translations", None)
    if cache is not None:
        # Caller just authenticated the emitted SPIR-V against this digest.
        key = (args.tool_identity, module["spirv_sha256"], stage, target, tuple(flags))
        if cache.restore(key, metal, abi):
            return abi, None
    run(args.spirv_val, "--target-env", target, spv)
    run(args.translate_stage, spv, stage, metal, abi, *flags)
    if digest(artifact(spv)) != module["spirv_sha256"]:
        raise ValueError("SPIR-V changed during translation")
    return abi, (key, metal, abi) if cache is not None else None


def array_image(stage, items, *, abi=False, check_plain=False):
    """Return the indexed graphics texture and sampler counts for ABI comparison."""
    if not isinstance(items, list) or not all(isinstance(item, dict) for item in items):
        raise ValueError("invalid indexed bindings")
    shape = ("shape", "2d_array") if abi else ("image_shape", 2)
    vertex = stage == "vertex"
    image_slots = (3, 4) if vertex else FRAGMENT_IMAGES
    sampler_slot = 57 if vertex else 122
    slots = [b.get("binding") for b in items]

    def sampling(b):
        return (b.get("type") in ("sampled_image", "sampler") if abi else
                b.get("kind") in (4, 6) or b.get("role") in (1, 2))

    if vertex:
        # RuntimeAbi::Stage::Main has base zero. VS loads may use only
        # array textures and no sampler, including loads from extended data.
        slots_expected = {i for i in (*image_slots, sampler_slot) if i in slots}
        if not slots_expected and not any(shape[0] in b or sampling(b) for b in items):
            return False
        if not slots_expected.intersection(image_slots):
            raise ValueError("invalid vertex image bindings")
    else:
        volume = any(b.get(shape[0]) == ("3d" if abi else 4) for b in items) or 72 in slots
        array = any(b.get(shape[0]) == shape[1] for b in items) or 69 in slots
        uint = 75 in slots
        if not (array or volume or uint or check_plain):
            return False
        if stage != "fragment":
            raise ValueError("invalid indexed array image")
        slots_expected = set()
        if array:
            slots_expected.add(69)
            # Pure texel fetches can omit the sampler binding entirely.
            # A nonzero usage mask will then fail the range check below.
            if 122 in slots:
                slots_expected.update((68, 122))
        if volume:
            slots_expected.update((72, 122))
        if uint:
            slots_expected.add(75)
        if not slots_expected or 68 in slots:
            slots_expected.add(68)
            if 122 in slots:
                slots_expected.add(122)
    counts = {}
    textures = set()
    masks = []
    for b in items:
        slot = b.get("binding")
        if not sampling(b) and slot not in image_slots and slot != sampler_slot and shape[0] not in b:
            continue
        if type(slot) is not int or slot not in slots_expected or slot in counts:
            raise ValueError("unexpected indexed sampling binding")
        sampler = slot == sampler_slot
        # Match bridge::Bindings. Samplers have a separate Metal slot namespace.
        limit = 16 if sampler else 128
        count = b.get("count")
        count_limit = 32 if vertex and not sampler else 64 if slot in (69, 75) else limit
        if type(count) is not int or not 1 <= count <= count_limit:
            raise ValueError("invalid indexed sampling count")
        counts[slot] = count
        expected = {"set": 0}
        if abi:
            expected.update(type="sampler" if sampler else "sampled_image", needs_byte_size=False)
            if not sampler:
                expected.update(shape="3d" if slot == 72 else "2d_array" if slot in (4, 69) else "2d",
                                sample_scalar="uint" if slot == 75 else "float")
            start = b.get("metal_index")
            if type(start) is not int or start < 0 or start + count > limit:
                raise ValueError("invalid indexed Metal slot")
            if not sampler:
                slots = range(start, start + count)
                if not textures.isdisjoint(slots):
                    raise ValueError("overlapping indexed Metal textures")
                textures.update(slots)
        else:
            expected.update(kind=6 if sampler else 4, role=2 if sampler else 1)
            if not sampler:
                expected.update(image_shape=4 if slot == 72 else 2 if slot in (4, 69) else 1)
            words = b.get("guest_descriptor")
            if (not isinstance(words, list) or len(words) != count * (4 if sampler else 8) or
                    any(type(w) is not int or not 0 <= w <= 0xffffffff for w in words)):
                raise ValueError("invalid indexed sampling descriptor")
            if vertex:
                width = 4 if sampler else 8
                for start in range(0, len(words), width):
                    if not any(words[start:start+width]):
                        raise ValueError("null vertex sampling descriptor")
                    if not sampler and ((words[start+1] >> 20) & 511) == 5:
                        raise ValueError("invalid vertex image scalar")
                    if not sampler and words[start+3] >> 28 != (13 if slot == 4 else 9):
                        raise ValueError("invalid vertex image dimension")
            usage = b.get("image_samplers")
            if (not isinstance(usage, list) or len(usage) != (0 if sampler else count) or
                    (slot == 75 and any(usage))):
                raise ValueError("invalid indexed sampler references")
            # A zero sampler mask can represent a texel fetch. Require a
            # populated 2D-array T# for each such element, never a null slot.
            if slot == 69:
                for i, mask in enumerate(usage):
                    if not mask and (words[i*8+3] >> 28 != 13 or
                                     not (words[i*8] or words[i*8+1] & 255)):
                        raise ValueError("invalid indexed array fetch")
            masks.extend(usage)
        if ((sampler and (shape[0] in b or "sample_scalar" in b)) or
                any(type(b.get(k)) is not type(v) or b[k] != v for k, v in expected.items())):
            raise ValueError("invalid indexed sampling metadata")
    # An image fetch without sampling legitimately has a zero mask.
    if (counts.keys() != slots_expected or sum(counts.get(i, 0) for i in image_slots) > 128 or
            any(type(mask) is not int or not 0 <= mask < (1 << counts.get(sampler_slot, 0)) for mask in masks)):
        raise ValueError("incomplete indexed sampling bindings")
    return counts


def check_fragment_activity(module):
    fields = ("image_active", "sampler_active")
    if not any(key in module for key in fields):
        return False
    if module.get("stage") != "fragment" or any(
            not isinstance(module.get(key), list) or any(type(bit) is not bool for bit in module[key])
            for key in fields):
        raise ValueError("invalid fragment activity")
    bindings = module.get("bindings")
    counts = array_image("fragment", bindings, check_plain=True)
    if any(b.get("role") == 6 for b in bindings):
        raise ValueError("unexpected flattened fragment SRT")
    images, samplers = (module[key] for key in fields)
    if (len(images) != sum(counts.get(slot, 0) for slot in FRAGMENT_IMAGES) or
            len(samplers) != counts.get(122, 0)):
        raise ValueError("unmatched fragment activity flags")
    disabled = sum(1 << i for i, active in enumerate(samplers) if not active)
    offset = 0
    for slot in (*FRAGMENT_IMAGES, 122):
        if slot not in counts:
            continue
        b = next(item for item in bindings if item.get("binding") == slot)
        width = 4 if slot == 122 else 8
        for i in range(counts[slot]):
            active = samplers[i] if slot == 122 else images[offset+i]
            if not active:
                if slot not in (68, 69, 122) or any(b["guest_descriptor"][width*i:width*(i+1)]):
                    raise ValueError("invalid inactive fragment descriptor")
            elif slot != 122 and b["image_samplers"][i] & disabled:
                raise ValueError("active image references inactive sampler")
        offset += counts[slot]
    return True


def check_graphics_buffers(module, reflection, *, mesh=False):
    """Match indexed vertex/fragment storage, flattened SRT and spilled shader data."""
    vertex = module["stage"] == "vertex"
    if (module["stage"] not in ("vertex", "fragment") or (mesh and vertex) or
            "flat_active" in module):
        raise ValueError("invalid graphics activity stage")
    active = module.get("buffer_active")
    if "buffer_active" in module and (not isinstance(active, list) or
            any(type(bit) is not bool for bit in active) or all(active)):
        raise ValueError("invalid graphics buffer activity")
    base = 0 if vertex else 65
    roles = {base: 0, base + 61: 6}
    if not vertex:
        roles[127] = 7
    buffers = {}
    for b in module.get("bindings", []):
        slot, count, role = b.get("binding"), b.get("count"), b.get("role")
        if type(slot) is not int:
            raise ValueError("invalid graphics binding number")
        if b.get("kind") != 1 and role not in (0, 6, 7) and slot not in roles:
            continue
        words = b.get("guest_descriptor")
        if (any(type(x) is not int for x in (slot, count, role, b.get("kind"), b.get("set"))) or
                slot in buffers or roles.get(slot) != role or b["kind"] != 1 or b["set"] != 0 or
                not isinstance(words, list) or not words or
                any(type(w) is not int or not 0 <= w <= 0xffffffff for w in words) or
                b.get("image_samplers") or "image_shape" in b):
            raise ValueError("invalid indexed storage binding")
        if role == 0:
            wide = mesh and active and 25 <= count <= 29
            if (not wide and not 1 <= count <= (24 if vertex else 8)) or len(words) != count * 4:
                raise ValueError("invalid indexed storage count")
            bounds = b.get("buffer_read_bound")
            if active and (len(active) != count or not isinstance(bounds, list) or len(bounds) != count or
                           any(type(n) is not int or not 0 <= n <= 0xffffffff for n in bounds)):
                raise ValueError("unmatched graphics buffer activity")
            for i in range(count):
                raw = words[i*4:i*4+4]
                if active and not active[i]:
                    if any(raw) or bounds[i]:
                        raise ValueError("invalid inactive graphics buffer")
                elif not (raw[0] or raw[1] & 0xffff):
                    raise ValueError("null active graphics buffer")
            for key in ("buffer_written", "buffer_atomic"):
                if not isinstance(b.get(key), list) or len(b[key]) != count or any(x is not False for x in b[key]):
                    raise ValueError("writable indexed storage")
        elif (count != 1 or len(words) > 256 or
              any(b.get(k) for k in ("buffer_written", "buffer_atomic", "buffer_extent", "buffer_read_bound"))):
            raise ValueError("invalid indexed auxiliary buffer")
        buffers[slot] = b

    # A spilled PS block takes the place of push constants. Buffer offsets
    # follow the active user words, packed four per dword, with zero bias.
    spill = buffers.get(127)
    count = buffers[base]["count"] if base in buffers else 0
    if active and not count:
        raise ValueError("missing graphics buffers")
    if mesh and base + 61 in buffers:
        raise ValueError("unexpected flattened mesh fragment SRT")
    if spill:
        words = spill["guest_descriptor"]
        users = module.get("shader_data_user_words")
        if (base + 61 in buffers or module.get("push_constants") != [] or not isinstance(users, list) or
                type(module.get("memory_offset_dword")) is not int or type(module.get("shader_data_dwords")) is not int or
                any(type(x) is not int or not 0 <= x < 32 for x in users) or users != sorted(set(users)) or
                module.get("memory_offset_dword") != len(users) or module.get("shader_data_dwords") != len(words) or
                len(words) != len(users) + (count + 3)//4 or any(words[len(users):]) or
                reflection.get("push_constant") is not None):
            raise ValueError("invalid indexed shader data")

    # translate_stage reserves buffer 30 only for a wide fragment array.
    # Texture and sampler indices are independent of this namespace.
    table = 30 if count >= 25 else 25
    first = 0 if spill else 1
    if not buffers and reflection.get("buffer_size_table_index") == 30:
        raise ValueError("unexpected wide indexed size table")
    if buffers:
        push = reflection.get("push_constant")
        if not spill and (not isinstance(push, dict) or type(push.get("metal_index")) is not int or
                          push["metal_index"] != 0 or push.get("declared_bytes") != 128):
            raise ValueError("invalid indexed push binding")
        if (type(reflection.get("buffer_size_table_index")) is not int or
                reflection["buffer_size_table_index"] != table):
            raise ValueError("invalid indexed size table")
    for r in reflection.get("resources", []):
        slot, start, n = r.get("binding"), r.get("metal_index"), r.get("count")
        if type(slot) is not int:
            raise ValueError("invalid graphics reflection slot")
        if r.get("type") != "storage_buffer" and slot not in roles:
            continue
        if (any(type(x) is not int for x in (slot, start, n, r.get("set"))) or
                r.get("type") != "storage_buffer" or r["set"] != 0 or slot not in buffers or
                n != buffers[slot]["count"] or start != (first if slot == base else first + count) or
                start + n > table or
                r.get("needs_byte_size") is not (slot == base)):
            raise ValueError("invalid indexed storage reflection")
        b = buffers.pop(slot)
        if slot != base:
            # Mesh PS spill bindings predate --indexed-auxiliary and have
            # their full extent fixed by the shader data contract above.
            if mesh and slot == 127 and "minimum_dwords" not in r:
                continue
            minimum = r.get("minimum_dwords")
            if type(minimum) is not int or not 1 <= minimum <= len(b["guest_descriptor"]):
                raise ValueError("indexed auxiliary read exceeds descriptor")
    if buffers:
        raise ValueError("incomplete indexed storage reflection")


def check_native_link(vertex, vertex_abi, fragment, fragment_abi):
    """The rasterizer provides only the builtin. Every guest varying still needs a producer."""
    def locations(rows):
        if not isinstance(rows, list) or any(not isinstance(row, dict) or
                type(row.get("location")) is not int or not 0 <= row["location"] < 32 for row in rows):
            raise ValueError("invalid native varying location")
        by_location = {row["location"]: row for row in rows}
        if len(by_location) != len(rows):
            raise ValueError("duplicate native varying")
        return by_location

    if (fragment_abi.get("native_barycentric") is not True or
            vertex is None or fragment["draw"].get("index_width") not in (2, 4)):
        raise ValueError("unsupported native barycentric stage")
    outputs = locations(vertex_abi.get("outputs"))
    inputs = locations(fragment_abi.get("inputs"))
    parameters = locations(fragment.get("fragment_parameters"))
    exports = vertex.get("parameter_exports")
    if (not isinstance(exports, list) or any(type(n) is not int for n in exports) or
            len(exports) != len(outputs) or set(exports) != outputs.keys() or
            inputs.keys() != parameters.keys() or not inputs.keys() <= outputs.keys()):
        raise ValueError("missing native varying producer")
    for location, target in inputs.items():
        source, param = outputs[location], parameters[location]
        if (type(param.get("source_location")) is not int or param["source_location"] != location or
                param.get("custom") is not False or param.get("per_vertex") is not False or
                type(param.get("flat")) is not bool or target.get("flat") is not param["flat"] or
                any(port.get("per_vertex") is not False or port.get("scalar") != "float" or
                    port.get("width") != 32 or port.get("components") != 4 for port in (source, target))):
            raise ValueError("unsupported native varying linkage")


def build_pair(run, args, snapshot, pair, ordinal, ranges=None):
    if ranges is None:
        run(args.first_draw, "--indexed-pair", snapshot, str(ordinal), pair)
    elif not getattr(args, "batch_stream", False):
        run(args.first_draw, "--indexed-stream-pair", snapshot, ranges, str(ordinal), pair)
    if pair.is_symlink() or not pair.is_dir():
        raise ValueError("invalid compiler output directory")
    draw = None
    mesh = (pair / "mesh.spv").exists()
    if mesh and ranges is None:
        raise ValueError("mesh requires stream provenance")
    vertex = vertex_abi = None
    stages = ("mesh", "fragment") if mesh else STAGES
    pending = []
    for stage in stages:
        spv = artifact(pair / (stage + ".spv"))
        module = json.loads(artifact(pair / (stage + ".json")).read_bytes())
        if (not isinstance(module, dict) or module.get("stage") != stage or
                module.get("capture_sha256") != args.sha256 or module.get("spirv_sha256") != digest(spv) or
                not isinstance(module.get("draw"), dict) or not module["draw"].get("index_count") or
                (draw is not None and module["draw"] != draw)):
            raise ValueError(f"pair{ordinal} {stage} metadata mismatch")
        draw = module["draw"]
        if ranges is not None:
            address = draw.get("segment_address")
            if (type(address) is not int or address <= 0 or address % 4 or
                    type(draw.get("ordinal")) is not int or draw["ordinal"] != ordinal):
                raise ValueError(f"pair{ordinal} {stage} stream draw mismatch")
        activity = check_fragment_activity(module)
        array = array_image(stage, module.get("bindings", []), check_plain=activity)
        extra = ["--simd32-vertex"] if stage == "vertex" else []
        if array and (4 if stage == "vertex" else 69) in array:
            extra.append("--indexed-array-image")
        if not mesh and any(b.get("role") in (6, 7) for b in module.get("bindings", [])):
            extra.append("--indexed-auxiliary")
        flags = [] if stage == "mesh" else ["--scalar-regions"]
        abi, entry = translate(run, args, spv, module, "vulkan1.2" if mesh else "vulkan1.1",
                               ["--inline-precise", *flags, *extra])
        if entry:
            pending.append(entry)
        reflection = json.loads(artifact(abi).read_bytes())
        if (not isinstance(reflection, dict) or reflection.get("entry_point") != stage + "_main" or
                array_image(stage, reflection.get("resources", []), abi=True, check_plain=activity) != array):
            raise ValueError(f"pair{ordinal} {stage} ABI mismatch")

        if "native_barycentric" in reflection:
            if mesh or stage != "fragment":
                raise ValueError("unsupported native barycentric stage")
            check_native_link(vertex, vertex_abi, module, reflection)
        if not mesh:
            if stage == "vertex":
                vertex, vertex_abi = module, reflection
            elif any(port.get("name") in ("gl_BaryCoordKHR", "gl_BaryCoordNoPerspKHR",
                                          "gl_BarycentricReciprocalW") for port in reflection.get("inputs", [])):
                raise ValueError("unlinked indexed barycentric varying")
        if stage != "mesh":
            check_graphics_buffers(module, reflection, mesh=mesh)
        if stage == "mesh":
            size = reflection.get("local")
            vertices = reflection.get("output_vertices")
            primitives = reflection.get("output_primitives")
            if (not grid_size(size) or size[1:] != [1, 1] or size[0] > 256 or
                    type(vertices) is not int or not 0 < vertices <= 256 or
                    type(primitives) is not int or not 0 < primitives <= 256 or
                    reflection.get("output_topology") not in ("point", "line", "triangle") or
                    type(reflection.get("writes_layer")) is not bool):
                raise ValueError(f"pair{ordinal} invalid mesh reflection")

    seal(pair, {name.replace("vertex.", "mesh.") for name in ARTIFACTS} if mesh else ARTIFACTS)
    for entry in pending:
        args.translations.remember(*entry)


def seal(directory, expected):
    if {p.name for p in directory.iterdir()} != expected:
        raise ValueError(f"{directory.name} unexpected output files")
    manifest = {name: digest(artifact(directory / name)) for name in sorted(expected)}
    (directory / "manifest.json").write_text(json.dumps(manifest, sort_keys=True) + "\n", encoding="ascii")


def grid_size(values):
    return (isinstance(values, list) and len(values) == 3 and
            all(type(v) is int and 0 < v <= 0xffffffff for v in values))


def check_grid_resource_activity(dispatch, bindings):
    fields = ("image_active", "sampler_active", "flattened_srt_active")
    if not any(key in dispatch for key in fields):
        return  # Older packs provide no evidence for inactive resources.
    for key in fields:
        if not isinstance(dispatch.get(key), list) or any(type(bit) is not bool for bit in dispatch[key]):
            raise ValueError("invalid grid resource activity")
    offsets = dict.fromkeys(fields, 0)
    for b in bindings:
        role, kind = b.get("role"), b.get("kind")
        if type(role) is not int or type(kind) is not int:
            raise ValueError("invalid grid resource role")
        if role == 1 and kind in (4, 5):
            key, width = fields[0], 8
        elif role == 2 and kind == 6:
            key, width = fields[1], 4
        elif role == 6 and kind == 1:
            key, width = fields[2], 1
        elif role in (1, 2, 6) or kind in (4, 5, 6):
            raise ValueError("grid activity role mismatch")
        else:
            continue
        count, words = b.get("count"), b.get("guest_descriptor")
        if (type(count) is not int or count <= 0 or not isinstance(words, list) or
                any(type(w) is not int or not 0 <= w < 2**32 for w in words)):
            raise ValueError("invalid grid activity descriptor")
        if width == 1:
            if count != 1 or offsets[key] or not words:
                raise ValueError("invalid grid SRT binding")
            count = len(words)
        start = offsets[key]
        if len(words) != count * width or start + count > len(dispatch[key]):
            raise ValueError("invalid grid activity extent")
        for i in range(count):
            if not dispatch[key][start+i] and any(words[i*width:(i+1)*width]):
                raise ValueError("nonzero inactive grid resource")
        offsets[key] += count
    if any(offsets[key] != len(dispatch[key]) for key in fields):
        raise ValueError("unmatched grid activity flags")


def check_grid_activity(dispatch, bindings):
    # The compiler strips format bits from scalar-only V#s. Preserve the
    # pre-normalization descriptor and an explicit control-flow decision.
    if not isinstance(bindings, list) or not all(isinstance(b, dict) for b in bindings):
        raise ValueError("invalid grid bindings")
    check_grid_resource_activity(dispatch, bindings)
    buffers = [b for b in bindings if b.get("role") == 0]
    active = dispatch.get("buffer_active")
    raw = dispatch.get("original_descriptors")
    if (len(buffers) > 1 or not isinstance(active, list) or
            any(type(x) is not bool for x in active) or not isinstance(raw, list) or
            len(raw) != len(active)*4 or any(type(x) is not int or not 0 <= x < 2**32 for x in raw)):
        raise ValueError("invalid grid activity")
    if not buffers:
        if active:
            raise ValueError("unexpected grid buffers")
        return
    b = buffers[0]
    normalized = b.get("guest_descriptor")
    if (not active or type(b.get("count")) is not int or b["count"] != len(active) or
            not isinstance(normalized, list) or len(normalized) != len(raw) or
            any(type(x) is not int or not 0 <= x < 2**32 for x in normalized)):
        raise ValueError("invalid grid buffer count")
    for flag in ("buffer_written", "buffer_read", "buffer_atomic"):
        if (not isinstance(b.get(flag), list) or len(b[flag]) != len(active) or
                any(type(x) is not bool for x in b[flag])):
            raise ValueError("invalid grid access flags")
    for i, enabled in enumerate(active):
        source = raw[i*4:i*4+4]
        target = normalized[i*4:i*4+4]
        if (any(source) != enabled or any(target) != enabled or
                (enabled and not (target[0] or target[1] & 0xffff))):
            raise ValueError("grid activity mismatch")
        if source != target and (not b["buffer_read"][i] or b["buffer_written"][i] or
                                 b["buffer_atomic"][i] or
                                 target != [source[0], source[1] & ~0x40000000, source[2], 0]):
            raise ValueError("grid normalization mismatch")


def check_grid_images(bindings, resources):
    # Metal shares one texture namespace across sampled and writable views.
    kinds = {4: "sampled_image", 5: "storage_image"}
    shapes = {1: "2d", 2: "2d_array", 4: "3d"}
    declared = {}
    for b in bindings:
        if type(b.get("kind")) is not int:
            raise ValueError("invalid compute binding kind")
        if b["kind"] not in kinds:
            continue
        key = b.get("binding")
        count = b.get("count")
        shape = b.get("image_shape")
        if (type(key) is not int or not 0 <= key <= 0xffffffff or key in declared or
                type(count) is not int or
                not 1 <= count <= 128 or type(shape) is not int or shape not in shapes or
                b.get("set") != 0 or type(b.get("set")) is not int):
            raise ValueError("invalid compute image declaration")
        declared[key] = (kinds[b["kind"]], shapes[shape], count)
    occupied = set()
    for r in resources:
        if not isinstance(r, dict):
            raise ValueError("invalid compute resource")
        if r.get("type") not in kinds.values():
            continue
        key, count, start = r.get("binding"), r.get("count"), r.get("metal_index")
        if (type(key) is not int or type(count) is not int or type(start) is not int or
                r.get("set") != 0 or type(r.get("set")) is not int or
                declared.pop(key, None) != (r["type"], r.get("shape"), count) or
                start < 0 or start + count > 128 or not occupied.isdisjoint(range(start, start + count))):
            raise ValueError("compute image reflection mismatch")
        if r.get("needs_byte_size") is not False:
            raise ValueError("unexpected compute image size requirement")
        if r["type"] == "sampled_image" and r["shape"] in ("2d_array", "3d"):
            if key != {"2d_array": 4, "3d": 7}[r["shape"]] or r.get("sample_scalar") != "float":
                raise ValueError("invalid compute sampled image view")
        occupied.update(range(start, start + count))
    if declared:
        raise ValueError("missing compute image reflection")


def build_grid(run, args, snapshot, grid, ordinal, ranges):
    if not getattr(args, "batch_stream", False):
        run(args.first_draw, "--indexed-stream-grid", snapshot, ranges, str(ordinal), grid)
    if grid.is_symlink() or not grid.is_dir():
        raise ValueError("invalid grid compiler output directory")
    spv = artifact(grid / "compute.spv")
    module = json.loads(artifact(grid / "compute.json").read_bytes())
    if (not isinstance(module, dict) or module.get("stage") != "compute" or
            module.get("capture_sha256") != args.sha256 or module.get("spirv_sha256") != digest(spv) or
            not isinstance(module.get("dispatch"), dict)):
        raise ValueError("grid metadata mismatch")
    dispatch = module["dispatch"]
    address = dispatch.get("segment_address")
    offset = dispatch.get("packet_word_offset")
    if (type(address) is not int or not 0 < address < 1 << 48 or address % 4 or
            type(offset) is not int or not 0 <= offset <= 0xffffffff or
            type(dispatch.get("ordinal")) is not int or dispatch["ordinal"] != ordinal or
            not grid_size(dispatch.get("groups")) or not grid_size(dispatch.get("local"))):
        raise ValueError("grid dispatch mismatch")
    check_grid_activity(dispatch, module.get("bindings"))
    abi, entry = translate(run, args, spv, module, "vulkan1.1", [])
    reflection = json.loads(artifact(abi).read_bytes())
    if (not isinstance(reflection, dict) or reflection.get("entry_point") != "compute_main" or
            not grid_size(reflection.get("local")) or not isinstance(reflection.get("resources"), list)):
        raise ValueError("grid ABI mismatch")
    check_grid_images(module["bindings"], reflection["resources"])
    seal(grid, {"compute.json", "compute.spv", "compute.metal", "compute.abi.json"})
    if entry:
        args.translations.remember(*entry)


def translation_tools(args):
    return tuple((tool, digest(tool)) for tool in (args.spirv_val, args.translate_stage))


def pack(args):
    if args.grid_count < 0 or (args.grid_count and args.ranges is None):
        raise ValueError("grid compilation requires a stream and nonnegative grid count")
    if args.count < 0 or not (args.count or args.grid_count) or not re.fullmatch(r"[0-9a-f]{64}", args.sha256):
        raise ValueError("expected positive count and lowercase SHA-256")
    for tool in (args.first_draw, args.spirv_val, args.translate_stage):
        if not tool.is_absolute() or not tool.is_file() or not os.access(tool, os.X_OK):
            raise ValueError(f"expected absolute executable path for {tool}")
    if getattr(args, "translations", None) is not None:
        args.tool_identity = translation_tools(args)
    if not args.capture.is_file():
        raise ValueError("expected a regular capture file")
    if args.ranges is not None and not args.ranges.is_file():
        raise ValueError("expected a regular ranges file")
    dest = args.output.absolute()
    if os.path.lexists(dest):
        raise FileExistsError(dest)
    with tempfile.TemporaryDirectory(prefix=".indexed-", dir=dest.parent) as root:
        work = Path(root)
        snapshot = work / "capture.ps5s"
        shutil.copyfile(args.capture, snapshot)
        snapshot.chmod(0o400)
        ranges = None
        if args.ranges is not None:
            ranges = work / "ranges.bin"
            shutil.copyfile(args.ranges, ranges)
            ranges.chmod(0o400)
            if ranges.stat().st_size == 16 and ranges.read_bytes() == bytes(16):
                raise ValueError("empty ranges record, omit --ranges and use the frame digest")
        if capture_digest(snapshot, ranges) != args.sha256:
            raise ValueError("capture SHA-256 mismatch")
        result = work / "result"
        env = dict(os.environ, ANYPS5_NO_SHADER_CACHE="1", ANYPS5_SHADER_CACHE_DIR=str(work / "cache"))

        def run(*command):
            subprocess.run(command, cwd=work, env=env, stdin=subprocess.DEVNULL, check=True)

        if ranges is not None and getattr(args, "batch_stream", False):
            if max(args.count, args.grid_count) > 4096:
                raise ValueError("invalid indexed batch count")
            run(args.first_draw, "--indexed-stream-batch", snapshot, ranges,
                str(args.count), str(args.grid_count), result)
            expected = {f"pair{i}" for i in range(args.count)} | {f"grid{i}" for i in range(args.grid_count)}
            if (result.is_symlink() or not result.is_dir() or
                    {entry.name for entry in result.iterdir()} != expected):
                raise ValueError("invalid indexed batch members")
            result.chmod(0o700)
        else:
            result.mkdir(mode=0o700)
        for ordinal in range(args.count):
            build_pair(run, args, snapshot, result / f"pair{ordinal}", ordinal, ranges)
        for ordinal in range(args.grid_count):
            build_grid(run, args, snapshot, result / f"grid{ordinal}", ordinal, ranges)
        if getattr(args, "translations", None) is not None:
            try:
                if translation_tools(args) != args.tool_identity:
                    raise ValueError("translation tools changed during export")
            except (OSError, ValueError):
                args.translations.clear()
                raise
        if capture_digest(snapshot, ranges) != args.sha256:
            raise ValueError("capture SHA-256 mismatch after compilation")
        if os.path.lexists(dest):
            raise FileExistsError(dest)
        result.rename(dest)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, metavar="CAPTURE.ps5s")
    parser.add_argument("output", type=Path, metavar="NEW_DIRECTORY")
    parser.add_argument("--ranges", type=Path, help="paired stream ranges file")
    parser.add_argument("--sha256", required=True,
                        help="frame SHA-256 or, with --ranges, SHA-256 of PS5I1 followed by "
                             "the frame and ranges, each prefixed by its LE64 byte length")
    parser.add_argument("--count", required=True, type=int)
    parser.add_argument("--grid-count", type=int, default=0, help="compute dispatch prefix length")
    for flag in ("--first-draw", "--spirv-val", "--translate-stage"):
        parser.add_argument(flag, required=True, type=Path, help="absolute path to trusted host tool")
    parser.add_argument("--batch-stream", action="store_true",
                        help="compile extended input with a single first_draw invocation")
    args = parser.parse_args(argv)
    try:
        pack(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"indexed_pack: {error}\n")


if __name__ == "__main__":
    main()
