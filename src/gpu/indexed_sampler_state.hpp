#pragma once

#include "gpu/commands.hpp"

namespace ps5::gpu {
struct IndexedSamplerState {
    bool wrap, r_wrap, linear, mip_linear;
    Word anisotropy;
    float bias;
    bool transparent_border{}; // U/V only. R has its own address mode.
};

// AnyPS5 7251c7a8 GuestSamplerResource.cpp::DecodeSamplerResource.
// A sampler can be shared by single-level and mipmapped textures. Its
// address modes and mip filter come from the sampler, not the image.
inline IndexedSamplerState indexed_sampler_state(std::array<Word,4> s) {
    const Word axes = s[0] & 511, ratio = s[0] >> 9;
    const Word mag = (s[2] >> 20) & 3, min = (s[2] >> 22) & 3;
    const Word mip = (s[2] >> 26) & 3;
    // With nearest XY filtering the max anisotropy field is inactive.
    // Decode addressing independently, including repeat and mixed R.
    const bool nearest = s[2] == 0x05000000;
    const bool clamp_linear = s[0] == 0x92 && s[2] == 0x05500000;
    // Require the supported Z filter, zero secondary bias, no flags
    // above the mip selector, and matching linear XY filters.
    const bool filtered = (s[2] & 0xf30fc000u) == 0x02000000 &&
                          mag == min && (mag & 1) && (mip == 1 || mip == 2);
    // GuestSamplerResource.cpp::toVkAddressMode maps 6 to border, 2
    // to edge. Only border-color type 0 (transparent black) is accepted.
    const bool border = axes == 0xb6; // (6,6,2)
    if (s[1] != 0xfff000 || s[3] || ratio > 4 ||
        (axes != 0 && axes != 0x12 && axes != 0x92 && !border) || (!nearest && !clamp_linear && !filtered))
        throw Error{"unsupported_indexed_sampler",0};

    // Convert signed S5.8 exactly to MTLSamplerDescriptor's S4.6.
    // Beyond +/-15, AnyPS5 DescriptorBindingBuilder specializes the shader
    // instead. This path cannot apply the bias a second time.
    const int bias = int((s[2] & 0x3fffu) ^ 0x2000u) - 0x2000;
    if (bias % 4 || bias < -15*256 || bias > 15*256)
        throw Error{"unsupported_indexed_sampler",0};
    return {axes == 0, axes != 0x92 && !border, mag != 0, mip == 2,
            mag == 3 ? 1u << ratio : 1u, float(bias)/256.f, border};
}
}
