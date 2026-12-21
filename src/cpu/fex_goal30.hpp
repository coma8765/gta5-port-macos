#pragma once

#include <array>

namespace ps5::cpu {
// Order is part of checked-pcs-v2 (bits 21 through 34). The live preset
// expands these before FEX caches any process-wide translation options.
inline constexpr std::array goal30_options{
    "PS5_FEX_GUARDLIT", "PS5_FEX_ENTRY_FAST", "PS5_FEX_FASTCUT", "PS5_FEX_CHECKPAGE",
    "PS5_FEX_SINGLE_ENTRY", "PS5_FEX_ENTRY_LOCAL", "PS5_FEX_REGCUT", "PS5_FEX_CUTMASK",
    "PS5_FEX_RAM_INLINE", "PS5_FEX_RAM_LIVE", "PS5_FEX_ADJACENT", "PS5_FEX_COLD_UNALIGNED",
    "PS5_FEX_VECTOR_PROOFS", "PS5_FEX_INLINE_DIVSS",
};
static_assert(goal30_options.size() == 14);
}
