#pragma once

#include "gpu/indexed_unorm_array.hpp"

namespace ps5::gpu {
inline constexpr bool indexed_small_texture_control(Word control) {
    return control == 0x90500204; // 2D, Standard4KB, mip zero, R001.
}

namespace indexed_small_texture_detail {
// AnyPS5 TextureTiling.cpp FillTiledMipLayout and TextureDetile.comp
// standardOffset use the same 64x64 R8 blocks for 2D and array slice zero.
// Adapt only the CPU decoder's local view. The shader binding stays 2D.
inline std::array<Word,8> single_layer(std::span<const Word> d) {
    if (d.size() != 8 || !indexed_small_texture_control(d[3]) ||
        (d[1] & ~0xc00000ffu) != (1u << 20) || d[4])
        throw Error{"unsupported_indexed_small_texture",0};
    std::array<Word,8> view;
    std::ranges::copy(d,view.begin());
    view[3] = 0xd0500204;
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
