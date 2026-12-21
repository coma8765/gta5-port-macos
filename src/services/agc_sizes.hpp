#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// NIDs: ps5rs 6122a08e data/stubs/by_library/libSceAgc.txt.
// Byte counts and argument widths: AnyPS5 7251c7a8 libSceAgc/{Acb,Cb,DcbFlow,DcbState,DcbDraw}/src,
// including draw, context, sync and register packet builders. Queries emit no packets.
struct AgcSizeImport {
    std::string_view nid, name;
    uint32_t bytes;
    enum class Rule { fixed, wait, nop, range, list, occlusion, context, event, write } rule = Rule::fixed;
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
    AgcSizeImport{"JOWmDrl+j20", "sceAgcCbSetUcRegisterRangeDirectGetSize", 0, AgcSizeImport::Rule::range},
    AgcSizeImport{"TGEZzUWLbrc", "sceAgcCbSetUcRegistersDirectGetSize", 0, AgcSizeImport::Rule::list},
    AgcSizeImport{"-vnlTPPXPrw", "sceAgcDcbAcquireMemGetSize", 32},
    AgcSizeImport{"1tB0xkLNjcw", "sceAgcDcbAtomicGdsGetSize", 44},
    AgcSizeImport{"oz6zQq1JwCE", "sceAgcDcbAtomicMemGetSize", 36},
    AgcSizeImport{"ms1xVoZ-Vwc", "sceAgcDcbBeginOcclusionQueryGetSize", 0, AgcSizeImport::Rule::occlusion},
    AgcSizeImport{"ou16V5hh5sg", "sceAgcDcbCondExecGetSize", 20},
    AgcSizeImport{"H6vHS5cidSA", "sceAgcDcbContextStateOpGetSize", 0, AgcSizeImport::Rule::context},
    AgcSizeImport{"b5u0Jzm8TF8", "sceAgcDcbCopyDataGetSize", 24},
    AgcSizeImport{"w8HVkEeXPv8", "sceAgcDcbDispatchIndirectGetSize", 12},
    AgcSizeImport{"2ccJz9LQI+w", "sceAgcDcbDmaDataGetSize", 28},
    AgcSizeImport{"WrdP9Zxx3lQ", "sceAgcDcbDrawIndexAutoGetSize", 12},
    AgcSizeImport{"6ee9Hd3EWXQ", "sceAgcDcbDrawIndexGetSize", 24},
    AgcSizeImport{"mStuvI0zOtc", "sceAgcDcbDrawIndexIndirectGetSize", 20},
    AgcSizeImport{"r98I08t+LOg", "sceAgcDcbDrawIndexIndirectMultiGetSize", 64},
    AgcSizeImport{"mR9j7+SfM34", "sceAgcDcbDrawIndexMultiInstancedGetSize", 60},
    AgcSizeImport{"qMlfB1ZhMDc", "sceAgcDcbDrawIndexOffsetGetSize", 20},
    AgcSizeImport{"cxPZ4Wgvdj8", "sceAgcDcbDrawIndirectGetSize", 20},
    AgcSizeImport{"pYoKs3lPy88", "sceAgcDcbDrawIndirectMultiGetSize", 64},
    AgcSizeImport{"P1CugZ99Uzc", "sceAgcDcbEndOcclusionQueryGetSize", 16},
    AgcSizeImport{"C4l9fB17t8w", "sceAgcDcbEventWriteGetSize", 0, AgcSizeImport::Rule::event},
    AgcSizeImport{"rUuVjyR+Rd4", "sceAgcDcbGetLodStatsGetSize", 20},
    AgcSizeImport{"VEGu4dixjUg", "sceAgcDcbJumpGetSize", 16},
    AgcSizeImport{"KjPeVduz6jU", "sceAgcDcbPrimeUtcl2GetSize", 20},
    AgcSizeImport{"zg6u-N6Otxs", "sceAgcDcbQueueEndOfShaderActionGetSize", 32},
    AgcSizeImport{"QIXCsbipds0", "sceAgcDcbRewindGetSize", 8},
    AgcSizeImport{"9S4noWrUI0s", "sceAgcDcbSetBaseDispatchIndirectArgsGetSize", 16},
    AgcSizeImport{"MMlmJAL7N5w", "sceAgcDcbSetBaseDrawIndirectArgsGetSize", 16},
    AgcSizeImport{"yheJGN-ay+A", "sceAgcDcbSetBoolPredicationEnableGetSize", 16},
    AgcSizeImport{"1DeUNpRIDDA", "sceAgcDcbSetCxRegisterDirectGetSize", 12},
    AgcSizeImport{"GBCh3zCihoU", "sceAgcDcbSetCxRegistersIndirectGetSize", 20},
    AgcSizeImport{"j4emHHndCPY", "sceAgcDcbSetIndexBufferGetSize", 12},
    AgcSizeImport{"mljzuGDZRQ4", "sceAgcDcbSetIndexCountGetSize", 8},
    AgcSizeImport{"AFIh8SQkYlQ", "sceAgcDcbSetIndexIndirectArgsGetSize", 16},
    AgcSizeImport{"ca4KPvp0qLQ", "sceAgcDcbSetIndexSizeGetSize", 12},
    AgcSizeImport{"6DFuRKT4C9w", "sceAgcDcbSetNumInstancesGetSize", 8},
    AgcSizeImport{"vLrBL8DQiz8", "sceAgcDcbSetPredicationDisableGetSize", 16},
    AgcSizeImport{"QhPDD513V0w", "sceAgcDcbSetShRegisterDirectGetSize", 12},
    AgcSizeImport{"nNlUtdDDvZ0", "sceAgcDcbSetShRegistersIndirectGetSize", 20},
    AgcSizeImport{"aP1Ki9G3++4", "sceAgcDcbSetUcRegisterDirectGetSize", 12},
    AgcSizeImport{"UQGTw4xRlcM", "sceAgcDcbSetUcRegistersIndirectGetSize", 20},
    AgcSizeImport{"XN+Iuu7XsM8", "sceAgcDcbSetZPassPredicationEnableGetSize", 16},
    AgcSizeImport{"+u6dKSLWM2o", "sceAgcDcbStallCommandBufferParserGetSize", 8},
    AgcSizeImport{"43WJ08sSugE", "sceAgcDcbWaitOnAddressGetSize", 0, AgcSizeImport::Rule::wait},
    AgcSizeImport{"p9tI+yTvx68", "sceAgcDcbWriteDataGetSize", 0, AgcSizeImport::Rule::write},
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
    case Rule::occlusion: return n == 0 ? 16 : n == 1 ? 288 : 0;
    case Rule::context: {
        constexpr std::array<uint32_t, 4> sizes{20, 108, 108, 128};
        return n < sizes.size() ? sizes[n] : 0;
    }
    case Rule::event: return (n & 0xfeu) == 0x38u ? 16 : 8; // low byte event types 56–57
    // Only the list variant checks overflow. The other formulas wrap at 32 bits.
    case Rule::write: return n * 4u + 16u;
    case Rule::nop: return n * 4u;
    case Rule::range: return (n + 2u) * 4u;
    case Rule::list:
        if (n > UINT32_MAX / 12u) throw std::runtime_error("agc_register_list_size_overflow");
        return n * 12u;
    }
    throw std::runtime_error("invalid_agc_size_rule");
}
}
