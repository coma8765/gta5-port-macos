#pragma once
#include "gpu/commands.hpp"

#include <algorithm>
#include <string>

namespace ps5::gpu {
inline constexpr std::size_t primitive_words = 113;

enum class PrimitiveRoute { interpolated, modulation_param0, modulation_param1 };

struct PrimitiveFetch {
    Word selector_sgpr;
    Word first_vgpr;
    std::size_t descriptor_offset;
    std::size_t offset;
};

// GFX1010 wave64. The selectors and V# table are indirect. The host must
// validate their contents before replacing the two indexed fetches with
// one packed float4 and RGBA8 record per Metal vertex.
class PrimitiveProgram {
    Word count{};
    std::array<PrimitiveFetch, 2> loads{};
    PrimitiveProgram() = default;
    friend PrimitiveProgram decode_primitive(std::span<const Word>);
public:
    static constexpr Word viewport_sgpr = 8, texture_sgpr = 12;
    static constexpr Word descriptors_sgpr = 16, selectors_sgpr = 18;
    static constexpr std::size_t record_bytes = 20;
    static constexpr std::size_t position_offset = 105, color_offset = 108, uv_offset = 110;
    Word vgpr_count() const { return count; }
    auto fetches() const { return loads; }
};

inline PrimitiveProgram decode_primitive(std::span<const Word> code) try {
    if (code.size() < primitive_words) throw Error{"truncated_shader", code.size()};
    if (code.size() > primitive_words) throw Error{"primitive_trailing_code", primitive_words};
    PrimitiveProgram p;
    auto expect = [&](unsigned pc, Word value, const char* reason) {
        if (code[pc] != value) throw Error{reason, pc};
    };

    // The scalar schedule fixes the ABI, selector fields and descriptor
    // lifetimes. Check SOP2 opcode, destination, both sources and any
    // literal together, reporting the instruction rather than its payload.
    enum class Op : Word {
        sub_i32 = 0x81800000, select = 0x85000000, select64 = 0x85800000,
        and32 = 0x87000000, or32 = 0x88000000, shl = 0x8f000000,
        shr64 = 0x90800000, bfe = 0x93800000, bfe64 = 0x94800000,
        shl4_add = 0x98800000
    };
    constexpr Word lo = 106, hi = 107, m0 = 124, exec = 126, zero = 128;
    auto scalar = [&](unsigned pc, Op op, Word dest, Word a, Word b) {
        expect(pc, Word(op) | (dest << 16) | (b << 8) | a, "invalid_primitive_scalar");
    };
    auto literal = [&](unsigned pc, Op op, Word dest, Word src, Word value) {
        scalar(pc, op, dest, src, 255);
        if (code[pc+1] != value) throw Error{"invalid_primitive_literal", pc};
    };
    auto extract = [&](unsigned pc, Word dst, Word src, Word bit, Word width) {
        literal(pc, Op::bfe, dst, src, bit | (width << 16));
    };
    auto equal = [&](unsigned pc, Word a, Word b) {
        expect(pc, 0xbf060000 | (b << 8) | a, "invalid_primitive_compare");
    };
    auto scalar_load = [&](unsigned pc, Word opcode, Word dst, Word base, Word offset = 125) {
        // GFX10 SMEM. SBASE encodes a pair index. SOFFSET is either null
        // or the VGPR-independent byte offset into the descriptor table.
        if (code[pc] != (opcode | (dst << 6) | (base >> 1)) || code[pc+1] != (offset << 25))
            throw Error{"invalid_primitive_load", pc};
    };
    auto scalar_wait = [&](unsigned pc) {
        expect(pc, 0xbf8cc07f, "missing_primitive_scalar_wait");
    };

    // Reserve primitives and vertices using the two byte counts in S3.
    // The primitive export must finish before V0 is used as a temporary.
    expect(0, 0xbfa00003, "unsupported_prefetch");
    extract(1, hi, 3, 8, 8);
    literal(3, Op::and32, 0, 3, 255);
    scalar(5, Op::shl, lo, hi, zero+12);
    scalar(6, Op::or32, m0, 0, lo);
    expect(7, 0xbf800000, "missing_primitive_nop");
    expect(8, 0xbf900009, "missing_primitive_allocation");
    scalar(9, Op::sub_i32, lo, zero+64, hi);
    scalar(10, Op::shr64, exec, 193, lo); // -1 >> (64 - primitive count)
    if (code[11] != 0xf8000941 || code[12]) throw Error{"invalid_primitive_export", 11};
    scalar(13, Op::sub_i32, lo, zero+64, 0);
    expect(14, 0xbf8cff0f, "missing_primitive_export_wait");
    scalar(15, Op::shr64, exec, 193, lo);

    // Permit renamed vector temporaries, including reuse of V8 after the
    // last index choice. A pending fetch cannot be read or overwritten.
    enum class Value {
        empty, index_v8, index_v5, index0, index1, pending,
        clip_z, clip_w, inv_width, inv_height, width, height, inv_tw, inv_th,
        x, y, z, w, r, g, b, a, norm_x, norm_y, u, v, clip_x, clip_y
    };
    using enum Value;
    std::array<Value, 256> registers{};
    registers[8] = index_v8;
    registers[5] = index_v5;
    p.count = 9;
    auto use = [&](unsigned pc, Word id, Value value) {
        if (id >= registers.size() || registers[id] != value)
            throw Error{"invalid_primitive_source", pc};
    };
    auto write = [&](unsigned pc, Word id, Value value) {
        if (registers[id] == pending) throw Error{"pending_primitive_load", pc};
        registers[id] = value;
        p.count = std::max(p.count, id + 1);
    };
    auto unary = [&](unsigned pc, Word opcode, Word source, Value result) {
        if ((code[pc] & 0xfe01ffff) != (opcode | source))
            throw Error{"invalid_primitive_unary", pc};
        write(pc, (code[pc] >> 17) & 255, result);
    };
    auto choose_index = [&](unsigned pc, Value result) {
        // V_CNDMASK_B32 with V8, V5 and the predicate in S[10:11].
        constexpr Word inputs = 264 | (261 << 9) | (10 << 18);
        if ((code[pc] & ~255u) != 0xd5010000 || code[pc+1] != inputs)
            throw Error{"invalid_primitive_index", pc};
        use(pc, 8, index_v8);
        use(pc, 5, index_v5);
        write(pc, code[pc] & 255, result);
    };
    auto fetch = [&](unsigned n, unsigned pc, unsigned descriptor_pc) {
        // IDXEN only, S[0:3] descriptor and unsigned selector offset in VCC_HI.
        const auto operands = code[pc+1];
        const auto dst = (operands >> 8) & 255;
        if (code[pc] != 0xe00c2000 || (operands >> 16) != (hi << 8) || dst > 252)
            throw Error{"invalid_primitive_fetch", pc};
        use(pc, operands & 255, n ? index1 : index0);
        for (Word i = 0; i < 4; ++i) write(pc, dst+i, pending);
        p.loads[n] = {4+n, dst, descriptor_pc, pc};
    };

    // Consume the selector pointer before its pair receives the viewport.
    // The texture shape then reuses the consumed viewport descriptor.
    unary(16, 0x7e000200, zero, clip_z);
    scalar_load(17, 0xf4040000, 4, p.selectors_sgpr);
    if (code[19] != 0xbe8603ff || code[20] != 0x022c0204)
        throw Error{"invalid_primitive_format_table", 19};
    if (code[21] != 0xbe8703ff || code[22] != 0x0fac03ac)
        throw Error{"invalid_primitive_format_table", 21};
    scalar_load(23, 0xf4240000, 18, p.viewport_sgpr);
    expect(25, 0xbf800000, "missing_primitive_nop");
    scalar_load(26, 0xf4240000, 8, p.texture_sgpr);
    unary(28, 0x7e000200, 0xf2, clip_w);
    scalar_wait(29);

    // For each selector, bits 0..4 choose the 16-byte descriptor, 26
    // chooses the index, and 14..25 give the additional byte offset.
    // A nonzero format in 7..13 replaces the format and low control bits
    // using a 12-bit lookup selected by bits 5..6.
    scalar(30, Op::shl, hi, 4, zero+4);
    extract(31, lo, 4, 26, 1);
    literal(33, Op::and32, hi, hi, 0x1f0);
    equal(35, zero, lo);
    scalar_load(36, 0xf4080000, 0, p.descriptors_sgpr, hi);
    scalar(38, Op::select64, 10, exec, zero);
    extract(39, 14, 4, 7, 7);
    extract(41, lo, 4, 5, 2);
    scalar(43, Op::shl, 15, 14, zero+12);
    literal(44, Op::shl4_add, hi, lo, 12 << 16);
    scalar_wait(46);
    literal(47, Op::and32, lo, 3, 0xfff80000);
    scalar(49, Op::bfe64, 12, 6, hi);
    scalar(50, Op::or32, lo, lo, 15);
    choose_index(51, index0);
    scalar(53, Op::or32, lo, lo, 12);
    extract(54, hi, 4, 14, 12);
    equal(56, 14, zero);
    unary(57, 0x7e005400, 18, inv_width);
    scalar(58, Op::select, 3, 3, lo);
    scalar(59, Op::shl, lo, 5, zero+4);
    fetch(0, 60, 36);

    // The second descriptor may reuse S[0:3] only after the first issue.
    literal(62, Op::and32, lo, lo, 0x1f0);
    extract(64, hi, 5, 26, 1);
    scalar_load(66, 0xf4080000, 0, p.descriptors_sgpr, lo);
    equal(68, zero, hi);
    unary(69, 0x7e005400, 19, inv_height);
    scalar(70, Op::select64, 10, exec, zero);
    extract(71, 4, 5, 7, 7);
    extract(73, hi, 5, 5, 2);
    scalar_wait(75);
    literal(76, Op::and32, 12, 3, 0xfff80000);
    scalar(78, Op::shl, lo, 4, zero+12);
    literal(79, Op::shl4_add, hi, hi, 12 << 16);
    scalar(81, Op::or32, 12, 12, lo);
    scalar(82, Op::bfe64, lo, 6, hi);
    choose_index(83, index1);
    scalar(85, Op::or32, lo, 12, lo);
    extract(86, hi, 5, 14, 12);
    equal(88, 4, zero);
    unary(89, 0x7e000a00, 9, height);
    scalar(90, Op::select, 3, 3, lo);
    unary(91, 0x7e000a00, 8, width);
    fetch(1, 92, 66);

    auto reciprocal = [&](unsigned pc, Value source, Value result) {
        const auto id = code[pc] & 255;
        use(pc, id, source);
        unary(pc, 0x7e005500, id, result);
    };
    reciprocal(94, height, inv_th);
    reciprocal(95, width, inv_tw);
    auto complete = [&](unsigned n, unsigned pc, std::array<Value, 4> values) {
        expect(pc, 0xbf8c3f70 | (1-n), "missing_primitive_vector_wait");
        for (unsigned i = 0; i < 4; ++i)
            registers[p.loads[n].first_vgpr+i] = values[i];
    };
    complete(0, 96, {x, y, z, w});
    auto mul = [&](unsigned pc, Value left, Value right, Value result) {
        const auto word = code[pc];
        if ((word & 0xfe000100) != 0x10000100) throw Error{"invalid_primitive_mul", pc};
        use(pc, word & 255, left);
        use(pc, (word >> 9) & 255, right);
        write(pc, (word >> 17) & 255, result);
    };
    mul(97, x, inv_width, norm_x);
    mul(98, y, inv_height, norm_y);
    mul(99, w, inv_th, v);
    mul(100, z, inv_tw, u);
    auto mad = [&](unsigned pc, Word scale, Value source, Word bias, Value result) {
        const auto id = (code[pc+1] >> 9) & 255;
        if ((code[pc] & ~255u) != 0xd5410000 ||
            code[pc+1] != (scale | ((256 + id) << 9) | (bias << 18)))
            throw Error{"invalid_primitive_mad", pc};
        use(pc, id, source);
        write(pc, code[pc] & 255, result);
    };
    mad(101, 0xf4, norm_x, 0xf3, clip_x);
    mad(103, 0xf5, norm_y, 0xf2, clip_y);
    auto output = [&](unsigned pc, Word control, std::initializer_list<Value> lanes) {
        expect(pc, control, "invalid_primitive_export");
        Word sources = code[pc+1];
        for (auto value : lanes) {
            use(pc, sources & 255, value);
            sources >>= 8;
        }
        if (sources) throw Error{"invalid_primitive_export", pc};
    };
    output(105, 0xf80008cf, {clip_x, clip_y, clip_z, clip_w});
    complete(1, 107, {r, g, b, a});
    output(108, 0xf800020f, {r, g, b, a});
    output(110, 0xf8000213, {u, v});
    expect(112, 0xbf810000, "missing_primitive_end");
    return p;
} catch (Error& e) {
    e.at_word("vertex", code);
    throw;
}

// Append to the selected fragment source. The host resolves the selector
// table and packs float4 + UNORM8x4, sets matching finite positive viewport
// and texture divisors, and supplies the triangle list in vertex_id order.
// This emits per-vertex arithmetic only. The guest primitive export does
// not by itself establish topology, clipping or interpolator configuration.
inline std::string emit_primitive(const PrimitiveProgram&, PrimitiveRoute route = PrimitiveRoute::interpolated) {
    std::string source = R"(
struct PrimitiveUniforms {
    float2 viewport;
    int2 texture_dimensions;
};
vertex )";
    source += route == PrimitiveRoute::interpolated ? "Interpolated" : "ModulationInput";
    source += R"( triangle(uint id [[vertex_id]], device const uint* vertices [[buffer(0)]],
                  constant PrimitiveUniforms& uniforms [[buffer(1)]]) {
    #pragma clang fp contract(off)
    device const uint* p = vertices + id * 5u;
    float4 input = as_type<float4>(uint4(p[0], p[1], p[2], p[3]));
    uint4 bytes = (uint4(p[4]) >> uint4(0, 8, 16, 24)) & 255u;
    float4 color = float4(bytes) / 255.0f;
    float2 xy = input.xy * (1.0f / uniforms.viewport);
    float2 uv = input.zw * (1.0f / float2(uniforms.texture_dimensions));
    float4 position = float4(2.0f * xy.x - 1.0f, 1.0f - 2.0f * xy.y, 0, 1);
)";
    switch (route) {
    case PrimitiveRoute::interpolated:
        return source + "    return {position, color, float4(uv, 0, 1)};\n}\n";
    case PrimitiveRoute::modulation_param0:
        return source + "    return {position, color.xy};\n}\n";
    case PrimitiveRoute::modulation_param1:
        return source + "    return {position, uv};\n}\n";
    }
    throw Error{"unsupported_primitive_route", 0};
}
}
