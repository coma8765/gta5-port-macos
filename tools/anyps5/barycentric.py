"""Supply the pinned compiler's smooth barycentric varying for triangle lists."""

import re

from frame_manifest import require

VERTEX_TOKEN = "ps5_perspective_barycentric"
FRAGMENT_TOKEN = "gl_BaryCoordKHR"


def plan(vertex, fragment, parameters, topology, first_vertex, vertex_count):
    guest = {p["location"] for p in parameters}
    extras = [p for p in fragment["inputs"] if p["location"] not in guest]
    if not any(p["name"] == FRAGMENT_TOKEN for p in extras):
        return None
    require(len(extras) == 1, "unsupported_additional_barycentric_input")
    target = extras[0]
    require(target["scalar"] == "float" and target["width"] == 32 and target["components"] == 3 and
            target["metal_interpolation"] == "center_perspective" and not target["per_vertex"],
            "unsupported_barycentric_interpolation")
    require(topology == 4 and vertex_count > 0 and vertex_count % 3 == 0 and
            0 <= first_vertex <= 0x7fffffff - vertex_count, "barycentrics_require_nonindexed_triangle_list")
    require(all(not p["per_vertex"] and not p["custom"] for p in parameters),
            "unsupported_per_vertex_barycentric_payload")
    used = {p["location"] for p in fragment["inputs"] + vertex["outputs"]}
    location = next((i for i in range(32) if i not in used), None)
    require(location is not None, "no_free_barycentric_varying_location")
    # Every vertex ID is >= first_vertex. Subtracting its residue instead
    # preserves the triangle ordinal without unsigned wrap, even for phase 1/2.
    return {"kind": "perspective_triangle_list_basis", "location": location,
            "basis_offset": first_vertex % 3,
            "source_fragment_location": target["location"], "vertex_start": first_vertex,
            "vertex_count": vertex_count, "interpolation": "center_perspective"}


def unique(lines, pattern, reason):
    matches = [match for line in lines if (match := re.fullmatch(pattern, line.strip()))]
    require(len(matches) == 1, reason)
    return matches[0]


def find_type(lines, opcode, operands):
    return next((match[1] for line in lines
                 if (match := re.fullmatch(rf"(%\d+) = {opcode} {re.escape(operands)}".rstrip(), line.strip()))),
                None)


def vertex_module(source, lowering):
    require(lowering["basis_offset"] == lowering["vertex_start"] % 3, "invalid_barycentric_basis_offset")
    lines = source.splitlines()
    require(sum(line.lstrip().startswith("OpEntryPoint ") for line in lines) == 1,
            "unsupported_vertex_entry_count")
    entry = unique(lines, r'OpEntryPoint Vertex (%\d+) "main"( .*)?', "unsupported_vertex_entry")
    vertex = unique(lines, r"OpDecorate (%\d+) BuiltIn VertexIndex", "missing_vertex_index")[1]
    require(vertex in (entry[2] or "").split(), "vertex_index_outside_entry_interface")
    pointer = unique(lines, rf"{vertex} = OpVariable (%\d+) Input", "unsupported_vertex_index_variable")[1]
    signed = unique(lines, rf"{pointer} = OpTypePointer Input (%\d+)", "unsupported_vertex_index_pointer")[1]
    unique(lines, rf"{signed} = OpTypeInt 32 1", "unsupported_vertex_index_type")

    declarations = []
    def type_id(opcode, operands, name):
        existing = find_type(lines, opcode, operands)
        if existing is not None:
            return existing
        value = "%ps5_" + name
        declarations.append(f"{value} = {opcode} {operands}".rstrip())
        return value

    f32 = type_id("OpTypeFloat", "32", "f32")
    u32 = type_id("OpTypeInt", "32 0", "u32")
    logic = type_id("OpTypeBool", "", "bool")
    vec3 = type_id("OpTypeVector", f"{f32} 3", "float3")
    out_ptr = type_id("OpTypePointer", f"Output {vec3}", "out_ptr")
    declarations.extend([
        f"%ps5_zero = OpConstant {f32} 0",
        f"%ps5_one = OpConstant {f32} 1",
        f"%ps5_first = OpConstant {u32} {lowering['basis_offset']}",
        f"%ps5_vertex0 = OpConstant {u32} 0",
        f"%ps5_vertex1 = OpConstant {u32} 1",
        f"%ps5_vertex2 = OpConstant {u32} 2",
        f"%ps5_vertices = OpConstant {u32} 3",
        f"%ps5_bary = OpVariable {out_ptr} Output",
    ])
    result = []
    declarations_written = False
    named = False
    entry_function = False
    wrote_return = 0
    for text in lines:
        line = text.strip()
        if line.startswith("OpEntryPoint "):
            result.append(text + " %ps5_bary")
            continue
        if not named and line.startswith(("OpDecorate ", "OpMemberDecorate ")):
            result.extend([
                f'OpName %ps5_bary "{VERTEX_TOKEN}"',
                f"OpDecorate %ps5_bary Location {lowering['location']}",
            ])
            named = True
        if match := re.fullmatch(r"(%\d+) = OpFunction .*", line):
            if not declarations_written:
                result.extend(declarations)
                declarations_written = True
            entry_function = match[1] == entry[1]
        if entry_function and line == "OpReturn":
            prefix = f"%ps5_ret{wrote_return}_"
            result.extend([
                f"{prefix}index = OpLoad {signed} {vertex}",
                f"{prefix}unsigned = OpBitcast {u32} {prefix}index",
                f"{prefix}local = OpISub {u32} {prefix}unsigned %ps5_first",
                f"{prefix}ordinal = OpUMod {u32} {prefix}local %ps5_vertices",
            ])
            for i in range(3):
                result.extend([
                    f"{prefix}is{i} = OpIEqual {logic} {prefix}ordinal %ps5_vertex{i}",
                    f"{prefix}weight{i} = OpSelect {f32} {prefix}is{i} %ps5_one %ps5_zero",
                ])
            result.extend([
                f"{prefix}weights = OpCompositeConstruct {vec3} {prefix}weight0 {prefix}weight1 {prefix}weight2",
                f"OpStore %ps5_bary {prefix}weights",
            ])
            wrote_return += 1
        if line == "OpFunctionEnd":
            entry_function = False
        result.append(text)
    require(named and wrote_return, "missing_vertex_barycentric_insertion_point")
    return "\n".join(result) + "\n"


def fragment_module(source, lowering):
    lines = source.splitlines()
    var = unique(lines, rf'OpName (%\d+) "{FRAGMENT_TOKEN}"', "missing_fragment_barycentric_symbol")[1]
    entry = unique(lines, r'OpEntryPoint Fragment %\d+ "main" (.*)', "unsupported_fragment_entry")
    require(var in entry[1].split(), "fragment_barycentric_outside_entry_interface")
    ptr = unique(lines, rf"{var} = OpVariable (%\d+) Input", "unsupported_barycentric_variable")[1]
    vec = unique(lines, rf"{ptr} = OpTypePointer Input (%\d+)", "unsupported_barycentric_pointer")[1]
    scalar = unique(lines, rf"{vec} = OpTypeVector (%\d+) 3", "unsupported_barycentric_type")[1]
    unique(lines, rf"{scalar} = OpTypeFloat 32", "unsupported_barycentric_scalar")
    decoration = unique(lines, rf"OpDecorate {var} (.*)", "unsupported_barycentric_decorations")
    require(decoration[1] == f"Location {lowering['source_fragment_location']}",
            "unexpected_barycentric_decoration")
    result = []
    for text in lines:
        if text.strip() == decoration[0]:
            result.append(f"OpDecorate {var} Location {lowering['location']}")
        else:
            result.append(text)
    return "\n".join(result) + "\n"
