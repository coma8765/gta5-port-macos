#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::services {
// sceNgs2SystemQueryBufferSize(const SystemOption*, ContextBufferInfo*) -> int32_t.
// https://github.com/shadps4-emu/shadPS4/blob/547a7f5494832680ed740ac4f77ca16f0c7d0ba7/src/core/libraries/ngs2/ngs2.cpp#L443
inline constexpr auto ngs2_query_nid = "pgFAiLR5qT4";

inline bool ngs2_query_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_query_nid);
}

class Ngs2 {
public:
    // Silent workspace model. Reserve system metadata and 32 float channels
    // at the default maximum grain, each with worst-case alignment padding.
    // This is an emulator sizing policy. Querying it opens no audio device.
    // shadPS4 revision above, ngs2.h:42-59 and ngs2_impl.cpp:138-140,180-203,392-394.
    static constexpr uint64_t system_buffer_size = (136 + 7) + (32 * 512 * 4 + 3);

    static uint32_t query(cpu::GuestMemory& memory, uint64_t options, uint64_t output) {
        if (options) throw std::runtime_error("unsupported_ngs2_options");

        // ContextBufferInfo is 64 bytes. Clear the buffer pointer and five
        // reserved words, leaving the final caller-owned userData untouched.
        // shadPS4 ngs2_impl.cpp:408-412,851-864. Layout corroborated by
        // https://github.com/boykopovar/AnyPS5/blob/18251e626141b2f8d3b6e8459270738d8a61b1d1/core/libs/prx/libSceNgs2.native/include/Ngs2Types.hpp#L182-L188
        static_assert(std::endian::native == std::endian::little);
        constexpr std::array<uint64_t, 7> fields{0, system_buffer_size};
        constexpr auto bytes = std::bit_cast<std::array<uint8_t, 56>>(fields);
        if (!output || memory.write(output, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_output_unwritable");
        return 0;
    }
};
}
