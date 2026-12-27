#pragma once
#include "scoped_effect_vertex.hpp"
#include "scoped_effect_pixel.hpp"
#include "scoped_effect_raster.hpp"
#include "gpu/guest_surface_write.hpp"
#include <map>

namespace ps5::runtime::live_profile {


inline void stage_chain_effect(const std::map<uint32_t,uint32_t>& cx,
        const std::map<uint32_t,uint32_t>& sh, const std::map<uint32_t,uint32_t>& uc,
        std::span<const uint8_t> vs, std::span<const uint8_t> ps, auto&& input,
        gpu::TiledSurface surface, auto&& writable, const ScopedWriteSet& journal) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_chain_effect");
    };
    auto get = [&](const auto& bank, uint32_t key) {
        require(bank.contains(key));
        return bank.at(key);
    };
    const auto count = (get(sh, 0x8b) >> 1) & 31;
    require((count == 4 || count == 6) && get(sh, 0x8b) == (0x30000 | (count << 1)) &&
            get(sh, 0xb) == 4 && get(uc, 0x242) == 7 && get(cx, 0x191) == 0 &&
            get(cx, 0x1b3) == 2 && get(cx, 0x1b4) == 2 && get(cx, 0x1c2) == 1);
    std::array<uint32_t,6> user{};
    for (unsigned i = 0; i < count; ++i) user[i] = get(sh, 0x8c + i);
    std::array<scoped_detail::ScopedEffectVertex,3> vertices;
    for (unsigned i = 0; i < vertices.size(); ++i)
        vertices[i] = scoped_detail::run_effect_vertex(vs, std::span(user).first(count), i, input);
    const auto pointer = get(sh, 0xc) | (uint64_t(get(sh, 0xd)) << 32);
    const auto pixel = scoped_detail::decode_effect_pixel(ps, pointer, input);
    require(get(cx, 0x1b6) == (pixel.textured ? 2u : 1u) && (!pixel.textured || get(cx, 0x192) == 1));
    scoped_detail::raster_effect_to(vertices, pixel, cx, input, surface, writable, &journal);
}
}
