#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile::scoped_detail {
// Khronos EXT_texture_compression_s3tc, COMPRESSED_RGBA_S3TC_DXT5_EXT.
// Keep the weighted numerators integral until normalization so filtering
// sees the fractional palette entries without an intermediate UNORM8 step.
inline std::array<float,4> bc3_texel(std::span<const uint8_t,16> block, unsigned x, unsigned y) {
    if (x >= 4 || y >= 4) throw std::runtime_error("invalid_scoped_bc3_coordinate");
    auto word = [&](unsigned at) -> unsigned { return block[at] | (block[at+1] << 8); };
    // BC3 uses all four colors for either ordering of the RGB565 endpoints.
    const unsigned c0 = word(8), c1 = word(10);
    constexpr std::array<unsigned,4> thirds{0,3,1,2};
    const unsigned weight = thirds[(block[12+y] >> (2*x)) & 3];
    auto channel = [&](unsigned shift, unsigned mask) {
        const unsigned a = (c0 >> shift) & mask, b = (c1 >> shift) & mask;
        return float((3-weight)*a + weight*b) / float(3*mask);
    };

    // A three-bit alpha selector can straddle a byte boundary.
    const unsigned bit = 3*(4*y+x);
    const unsigned code = (word(2+bit/8) >> (bit%8)) & 7;
    const unsigned a0 = block[0], a1 = block[1];
    float alpha;
    if (code < 2) alpha = block[code] / 255.f;
    else if (a0 <= a1 && code >= 6) alpha = float(code-6);
    else {
        const unsigned steps = a0 > a1 ? 7 : 5;
        const unsigned i = code-1;
        alpha = float((steps-i)*a0 + i*a1) / float(255*steps);
    }
    return {channel(11,31),channel(5,63),channel(0,31),alpha};
}
}
