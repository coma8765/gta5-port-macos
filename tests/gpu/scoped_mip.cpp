#include "scoped_mip.hpp"

#include <array>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_mip_test_failed");
}

void invalid(std::span<const uint8_t> tiled, unsigned level) {
    try {
        (void)scoped_mip_level(tiled, level);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "invalid_scoped_mip_layout");
        return;
    }
    throw std::runtime_error("accepted_invalid_mip");
}

void descriptors() {
    constexpr std::array<uint32_t,8> image{
        0x100000, 0xc8200000, 0x007fc07f, 0x90990f2e, 0, 0x00700090, 0, 0};
    auto small = image;
    small[2] = 0x001fc01f;
    small[3] = 0x90970f2e;
    small[5] = 0x00700070;
    check(scoped_small_mip_descriptor(small) && !scoped_mip_descriptor(small) &&
          !scoped_rect_mip_descriptor(small) && !scoped_small_mip_descriptor(image));
    check(!scoped_small_mip_descriptor(std::span(small).first(7)));
    auto rect = image;
    rect[2] = 0x003fc07f;
    check(scoped_rect_mip_descriptor(rect) && !scoped_mip_descriptor(rect));
    check(!scoped_rect_mip_descriptor(image));
    check(!scoped_rect_mip_descriptor(std::span(rect).first(7)));
    check(scoped_mip_descriptor(image));
    check(!scoped_mip_descriptor(std::span(image).first(7)));
    std::array<uint32_t,9> longer{};
    std::memcpy(longer.data(), image.data(), sizeof(image));
    check(!scoped_mip_descriptor(longer));
    auto changed = image;
    changed[0] = 0;
    check(!scoped_mip_descriptor(changed));
    changed[0] = 0x200000;
    check(scoped_mip_descriptor(changed));
    for (unsigned i = 1; i < image.size(); ++i) {
        for (unsigned bit = 0; bit < 32; ++bit) {
            changed = image;
            changed[i] ^= uint32_t{1} << bit;
            check(!scoped_mip_descriptor(changed));
            changed = small;
            changed[i] ^= uint32_t{1} << bit;
            check(!scoped_small_mip_descriptor(changed));
            changed = rect;
            changed[i] ^= uint32_t{1} << bit;
            check(!scoped_rect_mip_descriptor(changed));
        }
    }
}

void chain(unsigned width, bool rectangular) {
    // Store a unique four-channel address tag at every physical texel.
    // Verify all logical texels against independent byte-offset masks,
    // including the shared tail and crossings between 128x128 tiles.
    const bool small = width == 128;
    const unsigned levels = small ? 8 : 10;
    std::vector<uint8_t> data(small ? scoped_small_mip_bytes : rectangular ? scoped_rect_mip_bytes : scoped_mip_bytes);
    for (unsigned i = 0; i < data.size(); i += 4) {
        data[i] = uint8_t(i);
        data[i+1] = uint8_t(i >> 8);
        data[i+2] = uint8_t(i >> 16);
        data[i+3] = 0xa5;
    }
    const unsigned bases[] = {rectangular ? 0x40000u : 0x60000u,0x20000,0x10000,0x8000,0x4000,
                                  0x2000,0x1000,0x800,0x600,0x500};
    constexpr unsigned xmask[] = {4,8,0x80,0x200,0x800,0x2000,0x8000};
    constexpr unsigned ymask[] = {16,32,64,0x100,0x400,0x1000,0x4000};
    for (unsigned level = 0; level < levels; ++level) {
        const unsigned side = width >> level;
        constexpr unsigned heights[]{256,128,64,32,16,8,4,2,1,1};
        const unsigned height = rectangular ? heights[level] : side;
        const auto pixels = scoped_mip_level(data, level);
        check(pixels.size() == side * height * 4);
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < side; ++x) {
                unsigned address = bases[level + (small ? 2 : 0)] + ((y / 128) * (side / 128) + x / 128) * 65536;
                for (unsigned bit = 0; bit < 7; ++bit) {
                    if (x & (1u << bit)) address += xmask[bit];
                    if (y & (1u << bit)) address += ymask[bit];
                }
                check(!std::memcmp(pixels.data() + (y * side + x) * 4, data.data() + address, 4));
            }
        }
    }
    invalid(data, levels);
    invalid(data, UINT32_MAX);
    invalid(std::span(data).first(data.size()-1), levels - 1);
    data.push_back(0);
    invalid(data, 0);
}
}

int main() try {
    static_assert(scoped_mip_bytes == 0x160000);
    static_assert(scoped_rect_mip_bytes == 0xc0000);
    descriptors();
    static_assert(scoped_small_mip_bytes == 0x20000);
    chain(512, false);
    chain(512, true);
    chain(128, false);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
