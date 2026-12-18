#pragma once

#include "gpu/tiled.hpp"

namespace ps5::gpu {

enum class CompiledSampler { nearest_clamp, linear_repeat };

// Supported normalized, single-level modes. This is the GFX10 S# layout
// decoded by AnyPS5 7251c7a8, Graphics/src/GuestSamplerResource.cpp:
// clamp fields in dword 0, min/mag and mip mode in dword 2.
inline CompiledSampler decode_compiled_sampler(std::span<const Word, 4> words, size_t offset = 0) {
    constexpr std::array<Word,4> nearest{0x92,0xfff000,0x05000000,0};
    constexpr std::array<Word,4> linear{0,0xfff000,0x05500000,0};
    if (std::ranges::equal(words, nearest)) return CompiledSampler::nearest_clamp;
    if (std::ranges::equal(words, linear)) return CompiledSampler::linear_repeat;
    throw Error{"unsupported_compiled_sampler", offset, 0, 0, "resource"};
}

// AnyPS5 7251c7a8 classifies these descriptors in
// Graphics/src/GuestTextureResource.cpp::IsNullSampledTextureResource.
// This is for the compiled sampled-image path, never for storage images.
inline bool null_compiled_image(std::span<const Word, 8> words) {
    const auto type = words[3] >> 28;
    const auto format = (words[1] >> 20) & 0x1ff;
    return !(words[0] | (words[1] & 0xff)) || type <= 1 ||
           (type >= 8 && type <= 14 && (format == 0 || format == 0x1ff));
}

// A zero-filled 2D texture models ordinary color samples only. In
// particular, it must not supply a fabricated image size or LOD result.
inline bool supports_compiled_null_sampling(std::span<const Word> spirv) {
    if (spirv.size() < 5) return false;
    for (size_t i = 5; i < spirv.size();) {
        const Word count = spirv[i] >> 16;
        const Word opcode = spirv[i] & 0xffff;
        if (!count || count > spirv.size() - i) return false;
        // Reject comparison/projected samples, fetch/gather/read/write,
        // queries, sparse image instructions and image texel pointers.
        if ((opcode >= 89 && opcode <= 107) || (opcode >= 305 && opcode <= 316) ||
            opcode == 320 || opcode == 60)
            return false;
        i += count;
    }
    return true;
}

}
