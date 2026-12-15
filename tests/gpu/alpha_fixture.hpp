#pragma once
#include "gpu/commands.hpp"

namespace batch_shaders {
// LLVM 19 gfx1010 wave64, tests/gpu/alpha_composite.s.
inline constexpr ps5::gpu::Word alpha_composite[]{
    0xbfa00001, 0xbefc031c, 0xbeea047e, 0xbefe0a7e,
    0xc8100000, 0xc8140100, 0xc8110001, 0xc8150101,
    0xf0800808, 0x00c40004, 0xf0800808, 0x00c00104, 0xf0800808, 0x00c20404,
    0xbf8c3f71, 0x5e000101, 0xbf8c3f70, 0x5e0208f2,
    0xbefe046a, 0xf8001c0f, 0x00000001, 0xbf810000
};
}
