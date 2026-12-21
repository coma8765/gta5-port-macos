#include "services/agc_sizes.hpp"

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace ps5::services;

// Byte counts from AnyPS5 7251c7a8 libSceAgc/{Acb,Cb}/src. NIDs from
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
};
static_assert(std::size(queries) <= agc_sizes.size());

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
    // Register lists explicitly reject overflow at 12 bytes per entry.
    expect(19, 0x15555555u, 0xfffffffcu);
    for (auto arg : {0x15555556u, UINT32_MAX}) {
        try {
            (void)agc_size(19, {.rdi = arg});
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "agc_register_list_size_overflow") continue;
            throw;
        }
        throw std::runtime_error("oversized register list accepted");
    }
}
