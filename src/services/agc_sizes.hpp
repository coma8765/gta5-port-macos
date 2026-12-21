#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// NIDs: ps5rs 6122a08e data/stubs/by_library/libSceAgc.txt.
// Byte counts and argument widths: AnyPS5 7251c7a8 libSceAgc/{Acb,Cb}/src,
// Memory, Sync, Dispatch, Control, Branch and Registers. Queries emit no packets.
struct AgcSizeImport {
    std::string_view nid, name;
    uint32_t bytes;
    enum class Rule { fixed, wait, nop, range, list } rule = Rule::fixed;
};

inline constexpr std::array agc_sizes{
    AgcSizeImport{"ewobAQeMo5k", "sceAgcAcbAcquireMemGetSize", 32},
    AgcSizeImport{"hcIxS8pmXF4", "sceAgcAcbAtomicGdsGetSize", 44},
    AgcSizeImport{"da1Sm8-QDoU", "sceAgcAcbAtomicMemGetSize", 36},
    AgcSizeImport{"ozKzBP4aki4", "sceAgcAcbCondExecGetSize", 20},
    AgcSizeImport{"CbQh3DKMSno", "sceAgcAcbCopyDataGetSize", 24},
    AgcSizeImport{"PxKWV2fVAps", "sceAgcAcbDispatchIndirectGetSize", 16},
    AgcSizeImport{"M0ttm8h7SKA", "sceAgcAcbDmaDataGetSize", 28},
    AgcSizeImport{"Y-5vneiBtzk", "sceAgcAcbEventWriteGetSize", 8}, // independent of event type
    AgcSizeImport{"b-oySn+G2tE", "sceAgcAcbJumpGetSize", 16},
    AgcSizeImport{"eCjKaqeeQ5s", "sceAgcAcbPrimeUtcl2GetSize", 20},
    AgcSizeImport{"F8NLhWvFemI", "sceAgcAcbQueueEndOfShaderActionGetSize", 32},
    AgcSizeImport{"0ZOG0jc9nRg", "sceAgcAcbRewindGetSize", 8},
    AgcSizeImport{"idlaArvdXEs", "sceAgcAcbWaitOnAddressGetSize", 0, AgcSizeImport::Rule::wait},
    AgcSizeImport{"uZW-mqsxkrM", "sceAgcCbBranchGetSize", 56},
    AgcSizeImport{"FuVbkyKlf+s", "sceAgcCbCondWriteGetSize", 36},
    AgcSizeImport{"Abendgtz+3o", "sceAgcCbDispatchGetSize", 20},
    AgcSizeImport{"t7PlZ9nt5Lc", "sceAgcCbNopGetSize", 0, AgcSizeImport::Rule::nop},
    AgcSizeImport{"hL7C0IRpWZI", "sceAgcCbQueueEndOfPipeActionGetSize", 32},
    AgcSizeImport{"bxGoVxpdSPQ", "sceAgcCbSetShRegisterRangeDirectGetSize", 0, AgcSizeImport::Rule::range},
    AgcSizeImport{"yUBESvCCJ4I", "sceAgcCbSetShRegistersDirectGetSize", 0, AgcSizeImport::Rule::list},
};

// CopyData, EventWrite and WaitOnAddress return uint64_t in the guest ABI.
// Their answers fit in uint32_t and must be zero-extended into RAX.
inline uint32_t agc_size(size_t index, const cpu::Registers& r) {
    using Rule = AgcSizeImport::Rule;
    const auto& entry = agc_sizes.at(index);
    const auto n = static_cast<uint32_t>(r.rdi);
    switch (entry.rule) {
    case Rule::fixed: return entry.bytes;
    case Rule::wait: return n == 0 ? 56 : n == 1 ? 64 : 0;
    // Only the list variant checks overflow. The other formulas wrap at 32 bits.
    case Rule::nop: return n * 4u;
    case Rule::range: return (n + 2u) * 4u;
    case Rule::list:
        if (n > UINT32_MAX / 12u) throw std::runtime_error("agc_register_list_size_overflow");
        return n * 12u;
    }
    throw std::runtime_error("invalid_agc_size_rule");
}
}
