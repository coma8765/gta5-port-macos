#include "services/agc_sizes.hpp"

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace ps5::services;

// Byte counts from AnyPS5 7251c7a8 libSceAgc/{Acb,Cb,DcbFlow,DcbState,DcbDraw}/src. NIDs from
// ps5rs 6122a08e data/stubs/by_library/libSceAgc.txt.
struct Query {
    std::string_view nid, name;
    uint32_t zero, one, two;
};
constexpr Query queries[]{
    {"ewobAQeMo5k", "sceAgcAcbAcquireMemGetSize", 32, 32, 32},
    {"hcIxS8pmXF4", "sceAgcAcbAtomicGdsGetSize", 44, 44, 44},
    {"da1Sm8-QDoU", "sceAgcAcbAtomicMemGetSize", 36, 36, 36},
    {"ozKzBP4aki4", "sceAgcAcbCondExecGetSize", 20, 20, 20},
    {"CbQh3DKMSno", "sceAgcAcbCopyDataGetSize", 24, 24, 24},
    {"PxKWV2fVAps", "sceAgcAcbDispatchIndirectGetSize", 16, 16, 16},
    {"M0ttm8h7SKA", "sceAgcAcbDmaDataGetSize", 28, 28, 28},
    {"Y-5vneiBtzk", "sceAgcAcbEventWriteGetSize", 8, 8, 8},
    {"b-oySn+G2tE", "sceAgcAcbJumpGetSize", 16, 16, 16},
    {"eCjKaqeeQ5s", "sceAgcAcbPrimeUtcl2GetSize", 20, 20, 20},
    {"F8NLhWvFemI", "sceAgcAcbQueueEndOfShaderActionGetSize", 32, 32, 32},
    {"0ZOG0jc9nRg", "sceAgcAcbRewindGetSize", 8, 8, 8},
    {"idlaArvdXEs", "sceAgcAcbWaitOnAddressGetSize", 56, 64, 0},
    {"uZW-mqsxkrM", "sceAgcCbBranchGetSize", 56, 56, 56},
    {"FuVbkyKlf+s", "sceAgcCbCondWriteGetSize", 36, 36, 36},
    {"Abendgtz+3o", "sceAgcCbDispatchGetSize", 20, 20, 20},
    {"t7PlZ9nt5Lc", "sceAgcCbNopGetSize", 0, 4, 8},
    {"hL7C0IRpWZI", "sceAgcCbQueueEndOfPipeActionGetSize", 32, 32, 32},
    {"bxGoVxpdSPQ", "sceAgcCbSetShRegisterRangeDirectGetSize", 8, 12, 16},
    {"yUBESvCCJ4I", "sceAgcCbSetShRegistersDirectGetSize", 0, 12, 24},
    {"JOWmDrl+j20", "sceAgcCbSetUcRegisterRangeDirectGetSize", 8, 12, 16},
    {"TGEZzUWLbrc", "sceAgcCbSetUcRegistersDirectGetSize", 0, 12, 24},
    {"-vnlTPPXPrw", "sceAgcDcbAcquireMemGetSize", 32, 32, 32},
    {"1tB0xkLNjcw", "sceAgcDcbAtomicGdsGetSize", 44, 44, 44},
    {"oz6zQq1JwCE", "sceAgcDcbAtomicMemGetSize", 36, 36, 36},
    {"ms1xVoZ-Vwc", "sceAgcDcbBeginOcclusionQueryGetSize", 16, 288, 0},
    {"ou16V5hh5sg", "sceAgcDcbCondExecGetSize", 20, 20, 20},
    {"H6vHS5cidSA", "sceAgcDcbContextStateOpGetSize", 20, 108, 108},
    {"b5u0Jzm8TF8", "sceAgcDcbCopyDataGetSize", 24, 24, 24},
    {"w8HVkEeXPv8", "sceAgcDcbDispatchIndirectGetSize", 12, 12, 12},
    {"2ccJz9LQI+w", "sceAgcDcbDmaDataGetSize", 28, 28, 28},
    {"WrdP9Zxx3lQ", "sceAgcDcbDrawIndexAutoGetSize", 12, 12, 12},
    {"6ee9Hd3EWXQ", "sceAgcDcbDrawIndexGetSize", 24, 24, 24},
    {"mStuvI0zOtc", "sceAgcDcbDrawIndexIndirectGetSize", 20, 20, 20},
    {"r98I08t+LOg", "sceAgcDcbDrawIndexIndirectMultiGetSize", 64, 64, 64},
    {"mR9j7+SfM34", "sceAgcDcbDrawIndexMultiInstancedGetSize", 60, 60, 60},
    {"qMlfB1ZhMDc", "sceAgcDcbDrawIndexOffsetGetSize", 20, 20, 20},
    {"cxPZ4Wgvdj8", "sceAgcDcbDrawIndirectGetSize", 20, 20, 20},
    {"pYoKs3lPy88", "sceAgcDcbDrawIndirectMultiGetSize", 64, 64, 64},
    {"P1CugZ99Uzc", "sceAgcDcbEndOcclusionQueryGetSize", 16, 16, 16},
    {"C4l9fB17t8w", "sceAgcDcbEventWriteGetSize", 8, 8, 8},
    {"rUuVjyR+Rd4", "sceAgcDcbGetLodStatsGetSize", 20, 20, 20},
    {"VEGu4dixjUg", "sceAgcDcbJumpGetSize", 16, 16, 16},
    {"KjPeVduz6jU", "sceAgcDcbPrimeUtcl2GetSize", 20, 20, 20},
    {"zg6u-N6Otxs", "sceAgcDcbQueueEndOfShaderActionGetSize", 32, 32, 32},
    {"QIXCsbipds0", "sceAgcDcbRewindGetSize", 8, 8, 8},
    {"9S4noWrUI0s", "sceAgcDcbSetBaseDispatchIndirectArgsGetSize", 16, 16, 16},
    {"MMlmJAL7N5w", "sceAgcDcbSetBaseDrawIndirectArgsGetSize", 16, 16, 16},
    {"yheJGN-ay+A", "sceAgcDcbSetBoolPredicationEnableGetSize", 16, 16, 16},
    {"1DeUNpRIDDA", "sceAgcDcbSetCxRegisterDirectGetSize", 12, 12, 12},
    {"GBCh3zCihoU", "sceAgcDcbSetCxRegistersIndirectGetSize", 20, 20, 20},
    {"j4emHHndCPY", "sceAgcDcbSetIndexBufferGetSize", 12, 12, 12},
    {"mljzuGDZRQ4", "sceAgcDcbSetIndexCountGetSize", 8, 8, 8},
    {"AFIh8SQkYlQ", "sceAgcDcbSetIndexIndirectArgsGetSize", 16, 16, 16},
    {"ca4KPvp0qLQ", "sceAgcDcbSetIndexSizeGetSize", 12, 12, 12},
    {"6DFuRKT4C9w", "sceAgcDcbSetNumInstancesGetSize", 8, 8, 8},
    {"vLrBL8DQiz8", "sceAgcDcbSetPredicationDisableGetSize", 16, 16, 16},
    {"QhPDD513V0w", "sceAgcDcbSetShRegisterDirectGetSize", 12, 12, 12},
    {"nNlUtdDDvZ0", "sceAgcDcbSetShRegistersIndirectGetSize", 20, 20, 20},
    {"aP1Ki9G3++4", "sceAgcDcbSetUcRegisterDirectGetSize", 12, 12, 12},
    {"UQGTw4xRlcM", "sceAgcDcbSetUcRegistersIndirectGetSize", 20, 20, 20},
    {"XN+Iuu7XsM8", "sceAgcDcbSetZPassPredicationEnableGetSize", 16, 16, 16},
    {"+u6dKSLWM2o", "sceAgcDcbStallCommandBufferParserGetSize", 8, 8, 8},
    {"43WJ08sSugE", "sceAgcDcbWaitOnAddressGetSize", 56, 64, 0},
    {"p9tI+yTvx68", "sceAgcDcbWriteDataGetSize", 16, 20, 24},
};
static_assert(std::size(queries) == agc_sizes.size());

void expect(size_t i, uint64_t arg, uint32_t bytes) {
    if (agc_size(i, {.rax = UINT64_MAX, .rdi = arg, .rsi = 123, .rdx = 456}) != bytes)
        throw std::runtime_error(std::string(queries[i].name) + " argument " + std::to_string(arg));
}
} // namespace

int main() {
    for (size_t i = 0; i < std::size(queries); ++i) {
        const auto& query = queries[i];
        if (agc_sizes[i].nid != query.nid || agc_sizes[i].name != query.name)
            throw std::runtime_error("incorrect AGC import " + std::string(query.name));
        expect(i, 0, query.zero);
        expect(i, 1, query.one);
        expect(i, 2, query.two);
        expect(i, 0xdeadbeef00000001ull, query.one);
    }

    try {
        (void)agc_size(agc_sizes.size(), {});
        throw std::runtime_error("out-of-range AGC size index accepted");
    } catch (const std::out_of_range&) {}

    expect(7, UINT64_MAX, 8); // Event type ignored.
    expect(12, 256, 0); // Wait size is uint32_t, not a byte.
    expect(12, UINT64_MAX, 0);
    // NOP and register range use wrapping uint32_t arithmetic.
    expect(16, 0x3fffffffu, 0xfffffffcu);
    expect(16, 0x40000000u, 0);
    expect(18, 0x3ffffffdu, 0xfffffffcu);
    expect(18, 0x3ffffffeu, 0);
    expect(18, UINT64_MAX, 4);
    expect(20, 0x3ffffffeu, 0);
    expect(25, UINT32_MAX, 0);
    expect(27, 3, 128);
    expect(27, 4, 0);
    expect(27, UINT32_MAX, 0);
    expect(40, 0x37, 8);
    expect(40, 0x38, 16);
    expect(40, 0x39, 16);
    expect(40, 0x3a, 8);
    expect(40, 0xffffff38, 16);
    expect(63, 256, 0);
    expect(64, 0x3ffffffbu, 0xfffffffcu);
    expect(64, 0x3ffffffcu, 0);
    expect(64, UINT32_MAX, 12);
    // Register lists explicitly reject overflow at 12 bytes per entry.
    for (size_t index : {19u, 21u}) {
        expect(index, 0x15555555u, 0xfffffffcu);
        for (auto arg : {0x15555556u, UINT32_MAX}) {
            try {
                (void)agc_size(index, {.rdi = arg});
            } catch (const std::runtime_error& e) {
                if (std::string_view(e.what()) == "agc_register_list_size_overflow") continue;
                throw;
            }
            throw std::runtime_error("oversized register list accepted");
        }
    }
}
