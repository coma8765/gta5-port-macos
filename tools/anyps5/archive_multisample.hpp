#pragma once
#include "archive_bindings.hpp"
#include "gpu/buffer_view.hpp"

namespace archive_graphics {
// A draw must independently establish this uncompressed RGBA8 R64KB_X
// surface with identity sample-to-fragment mapping. A T# alone cannot.
struct MultisampleSurface {
    ps5::gpu::Address base;
    unsigned width, height, samples, fragments;
    bool identity_mapping = false; // Equal counts alone do not prove this.
};

// AnyPS5 MultisampleTextureLayout::Offset and MultisampleSwizzleEquations,
// kR64KBX, four bytes, four fragments, layer zero, zero pipe/bank XOR.
// Bits 8..11 and 14..15 also depend on coordinates outside the 64x64 block.
inline unsigned rgba8_msaa_block_offset(unsigned x, unsigned y, unsigned sample) {
    return ((x & 3) << 2) | ((y & 7) << 4) | ((x & 4) << 5) |
           (((x ^ y) & 24) << 5) | ((((x >> 1) ^ y) & 32) << 5) |
           (((x ^ (y >> 1)) & 32) << 6) | ((y & 8) << 9) | ((x & 16) << 9) |
           (((sample ^ (y >> 6)) & 3) << 14);
}

struct MultisampleLoad {
    DescriptorRef image;
    unsigned x_reg, y_reg, sample_reg, dmask;

    // Read only the current user bank. Never reuse a previously bound view.
    std::vector<float> read(std::span<const uint32_t> user, const MultisampleSurface& surface,
                            std::span<const ps5::gpu::Snapshot> memory, auto get) const {
        using namespace ps5::gpu;
        const auto t = descriptor<8>(image, {}, {}, user);
        const Address base = (Address(t[0]) << 8) | (Address(t[1] & 255) << 40);
        const Word width = 1 + ((t[1] >> 30) | ((t[2] & 0xfff) << 2));
        const Word height = 1 + ((t[2] >> 14) & 0x3fff);
        // SampleMultisampleTarget::TargetDescriptor and ResourceMaterializer:
        // TYPE=14, BASE_LEVEL=0, LAST_LEVEL=MAX_MIP=log2(fragments).
        if (!base || (base & 0xffff) || (t[1] & 0x3fffff00) != (56u << 20) ||
            (t[2] & 0xf0003000) || t[3] != 0xe1b20fac || t[4] || t[5] != 0x20 || t[6] || t[7] ||
            base != surface.base || width != surface.width || height != surface.height ||
            surface.samples != 4 || surface.fragments != 4 || !surface.identity_mapping ||
            !dmask || dmask > 15)
            throw Error{"unsupported_multisample_view", 0, base, 0, "resource"};

        const Word x = get(x_reg), y = get(y_reg), sample = get(sample_reg);
        if (x >= width || y >= height || sample >= surface.samples)
            throw Error{"invalid_multisample_index", 0, base, 0, "resource"};
        const Address columns = (width + 63) / 64;
        const auto bytes = resource_range(base, columns * ((height + 63) / 64) * 65536, memory);
        const Address block = (y / 64) * columns + x / 64;
        const Address offset = block * 65536 + rgba8_msaa_block_offset(x, y, sample);
        std::vector<float> result;
        for (unsigned lane = 0; lane < 4; ++lane)
            if (dmask & (1u << lane)) result.push_back(bytes[offset + lane] / 255.0f);
        return result;
    }
};
}
