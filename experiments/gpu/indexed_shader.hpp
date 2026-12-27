#pragma once

#include "gpu/shader/interpolation.hpp"
#include "scoped_indexed.hpp"

#include <cstring>

namespace ps5::gpu {
// GFX10 wave64 indexed primitives. S3 carries vertex and primitive counts,
// V0 the primitive export, V5 the vertex index, S12:13 the V# table.
// Return the descriptor index, which must match the live stream selection.
inline Word decode_indexed_vertex(std::span<const Word> words) try {
    size_t pc = 0;
    auto next = [&] {
        if (pc == words.size()) throw Error{"truncated_indexed_vertex", pc};
        return words[pc++];
    };
    auto expect = [&](Word value, const char* reason) {
        if (next() != value) throw Error{reason, pc-1};
    };
    // Reserve waves, export primitive indices, then switch EXEC to vertices.
    constexpr Word allocation[]{
        0x93ebff03, 0x00080008, 0x8f6a8c6b, 0x8700ff03, 0xff, 0x887c6a00,
        0xbf900009, 0x81ea6bc0, 0x90fe6ac1, 0xf8000941, 0, 0x81ea00c0, 0xbf8cff0f, 0x90fe6ac1};
    for (Word op : allocation) expect(op, "invalid_indexed_vertex_allocation");
    expect(0xf4080406, "unsupported_indexed_vertex_descriptor");
    const auto offset = next();
    if ((offset & ~0x1f0u) != 0xfa000000)
        throw Error{"invalid_indexed_vertex_descriptor_offset", pc-1};
    expect(0xbf8cc07f, "missing_indexed_descriptor_wait");

    // Two independent MUBUF reads with IDXEN. Track their destinations
    // through EXP so scheduling and register numbering are immaterial.
    Word xy = 0, uv = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const auto op = next(), fields = next(), dst = (fields >> 8) & 255;
        if ((fields & ~0xff00u) != 0x80040005)
            throw Error{"unsupported_indexed_vertex_binding", pc-2};
        if (op == 0xe0342018 && !xy && dst >= 6 && dst <= 14) xy = dst;
        else if (op == 0xe0382000 && !uv && dst >= 6 && dst <= 12) uv = dst;
        else throw Error{"unsupported_indexed_vertex_fetch", pc-2};
    }
    if (xy < uv+4 && uv < xy+2) throw Error{"overlapping_indexed_vertex_fetch", pc-2};
    expect(0x7e040280, "invalid_indexed_clip_z");
    expect(0x7e0602f2, "invalid_indexed_clip_w");
    const auto wait = next();
    if (wait != 0xbf8c3f70 && wait != 0xbf8c0000) throw Error{"missing_indexed_vertex_wait", pc-1};
    expect(0xf80008cf, "missing_indexed_position");
    expect(0x03020000 | xy | ((xy+1)<<8), "invalid_indexed_position");
    expect(0xf800023f, "missing_indexed_uv");
    expect(0x03020100 + uv*0x01010101, "invalid_indexed_uv");
    expect(0xf800020f, "missing_indexed_color");
    expect(0x03030303, "invalid_indexed_color");
    expect(0xbf810000, "missing_indexed_vertex_end");
    return (offset >> 4) & 31;
} catch (Error& e) {
    e.at_word("vertex", words);
    throw;
}

struct IndexedProgram {
    IndexedVariant variant;
    std::optional<Word> stream{};
};

// Both supported schedules end within 32 words. Do not scan through
// literals looking for S_ENDPGM or interpret following allocation metadata.
inline std::vector<Word> indexed_words(std::span<const uint8_t> bytes, const char* stage) {
    if (bytes.empty() || bytes.size() % 4) throw Error{"invalid_indexed_code", bytes.size()/4, 0, 0, stage};
    std::vector<Word> words(std::min<size_t>(32, bytes.size()/4));
    std::memcpy(words.data(), bytes.data(), words.size()*4);
    return words;
}

inline IndexedVariant decode_indexed_fragment(std::span<const Word> words) {
    const auto pixel = decode_interpolation(words.first(std::min<size_t>(29, words.size())));
    if (pixel.m0_sgpr() != 16 || pixel.resource_sgpr() != 0 || pixel.sampler_sgpr() != 8)
        throw Error{"unsupported_indexed_fragment_binding", pixel.sample_offset(), 0, 0, "fragment"};
    for (Word i = 0; i < 4; ++i) {
        const auto product = pixel.rgba()[i];
        if (product.sampled != i || product.input.channel != i)
            throw Error{"unsupported_indexed_product", product.offset, 0, 0, "fragment"};
    }
    // The validated clamp texture has one texel, so XY and YX coincide.
    return IndexedVariant::interpolated;
}
}
