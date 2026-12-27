#pragma once

#include "gpu/indexed_unorm_array.hpp"

namespace ps5::gpu {
inline constexpr bool indexed_small_texture_control(Word control) {
    // Single-level R8 2D views, Standard4KB R001 or Standard64KB 000R.
    return control == 0x90500204 || control == 0x90900800;
}

namespace indexed_small_texture_detail {
// AnyPS5 TextureTiling.cpp FillTiledMipLayout and TextureDetile.comp
// standardOffset use identical R8 blocks for 2D and array slice zero.
// Adapt only the CPU decoder's local view. The shader binding stays 2D.
inline std::array<Word,8> single_layer(std::span<const Word> d) {
    if (d.size() != 8 || !indexed_small_texture_control(d[3]) ||
        (d[1] & ~0xc00000ffu) != (1u << 20) || d[4])
        throw Error{"unsupported_indexed_small_texture",0};
    std::array<Word,8> view;
    std::ranges::copy(d,view.begin());
    // The raw plane has one byte per texel. Selectors belong to the
    // sampled view and never change the stored bytes.
    view[3] = d[3] == 0x90900800 ? 0xd0900204 : 0xd0500204;
    return view;
}
}

inline IndexedUnormArrayLayout indexed_small_texture_layout(std::span<const Word> d) {
    return indexed_unorm_array_layout(indexed_small_texture_detail::single_layer(d));
}

inline IndexedUnormArray indexed_small_texture(std::span<const Word> d, std::span<const Snapshot> memory) {
    return indexed_unorm_array(indexed_small_texture_detail::single_layer(d),memory);
}
}
