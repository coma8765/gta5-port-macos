#include "realtime_surface_write.hpp"
#include "realtime_upload.hpp"

#include <algorithm>
#include <iostream>
#include <random>
#include <string_view>
#include <vector>

using namespace ps5::gpu;

int main() {
    // Mix prefixed vertex streams and unprefixed constants. Every byte
    // actually fetched must be past the preceding immutable payload.
    for (size_t next : {0u, 1u, 255u, 256u, 257u, 4194304u}) {
        for (size_t prefix : {0u, 32u, 192u, 256u, 31520u, 16777216u}) {
            const auto binding = realtime_detail::upload_offset(next, prefix);
            if (binding % 256 || binding + prefix < next ||
                (binding && binding + prefix - next >= 256)) return 4;
        }
    }
    std::mt19937 rng(31);
    for (const auto format : {TiledPixelFormat::rgba8_unorm, TiledPixelFormat::rg16_float,
                              TiledPixelFormat::rgba16_float}) {
        for (auto [w,h] : {std::pair{1u,1u}, {127u,63u}, {128u,128u}, {129u,129u},
                           {320u,180u}, {513u,257u}}) {
            const auto surface = color_tiles(65536, w, h, format);
            std::vector<uint8_t> tiled(surface.size), linear(size_t(surface.row_bytes()) * h);
            std::generate(tiled.begin(), tiled.end(), [&] { return rng() & 255; });
            auto check = tiled;
            realtime_detail::unpack_attachment(surface, tiled, linear);
            // Independent per-pixel equation also checks preservation of padding.
            write_guest_surface(surface, linear, check);
            if (check != tiled) return 1;
            const auto saved = linear;
            for (int i = 0; i < 2; ++i) {
                try {
                    realtime_detail::unpack_attachment(surface, std::span(tiled).first(tiled.size() - i),
                                                        std::span(linear).first(linear.size() - (1-i)));
                    return 2;
                } catch (const Error& error) {
                    if (std::string_view(error.reason) != "invalid_initial_attachment_extent" ||
                        linear != saved) return 3;
                }
            }
        }
    }
}
