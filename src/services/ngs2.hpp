#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ps5::services {
// sceNgs2SystemQueryBufferSize(const SystemOption*, ContextBufferInfo*) -> int32_t.
// https://github.com/shadps4-emu/shadPS4/blob/547a7f5494832680ed740ac4f77ca16f0c7d0ba7/src/core/libraries/ngs2/ngs2.cpp#L443
inline constexpr auto ngs2_query_nid = "pgFAiLR5qT4";

inline bool ngs2_query_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_query_nid);
}

// sceNgs2SystemCreate(const SystemOption*, const ContextBufferInfo*, uintptr_t*).
// Same revision, ngs2.cpp:435 and ngs2_impl.cpp:449-479,866-879.
inline constexpr auto ngs2_create_nid = "koBbCMvOKWw";

inline bool ngs2_create_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNgs2.prx", ngs2_create_nid);
}

class Ngs2 {
public:
    // Silent workspace model. Reserve system metadata and 32 float channels
    // at the default maximum grain, each with worst-case alignment padding.
    // This is an emulator sizing policy. Querying it opens no audio device.
    // shadPS4 revision above, ngs2.h:42-59 and ngs2_impl.cpp:138-140,180-203,392-394.
    static constexpr uint64_t system_buffer_size = (136 + 7) + (32 * 512 * 4 + 3);

    struct System {
        uint64_t workspace, size, user_data;
    };
    static constexpr uint64_t system_handle = 1;

    const System* lookup(uint64_t handle) const {
        return handle == system_handle && system_ ? &*system_ : nullptr;
    }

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

    // One silent system per session. Guest storage stays caller-owned. No
    // worker, audio backend, renderer or host pointer is exposed to the guest.
    uint32_t create(cpu::GuestMemory& memory, uint64_t options, uint64_t context, uint64_t output) {
        if (options) throw std::runtime_error("unsupported_ngs2_options");
        if (system_) throw std::runtime_error("ngs2_already_created");
        std::array<uint8_t, 64> bytes{};
        if (!context || memory.read(context, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_context_unreadable");
        const auto fields = std::bit_cast<std::array<uint64_t, 8>>(bytes);
        const System next{fields[0], fields[1], fields[7]};
        for (size_t i = 2; i < 7; ++i)
            if (fields[i]) throw std::runtime_error("unsupported_ngs2_context");
        if (!next.workspace || next.size < system_buffer_size ||
            next.workspace > UINT64_MAX - next.size)
            throw std::runtime_error("invalid_ngs2_workspace");
        if (!output || output > UINT64_MAX - 8)
            throw std::runtime_error("ngs2_output_unwritable");
        if (overlap(context, 64, output, 8) ||
            overlap(next.workspace, next.size, context, 64) ||
            overlap(next.workspace, next.size, output, 8))
            throw std::runtime_error("ngs2_buffer_overlap");

        // Preserve alignment slack. At the first aligned address, initialize
        // the silent SystemInfo and the following 32-channel work area.
        std::vector<uint8_t> original(system_buffer_size);
        if (memory.read(next.workspace, original) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_workspace_unreadable");
        auto initialized = original;
        auto info = initialized.data() + ((-next.workspace) & 7);
        std::memset(info, 0, 136 + 32 * 512 * 4);
        auto put = [info](size_t offset, auto value) {
            std::memcpy(info + offset, &value, sizeof(value));
        };
        put(16, system_handle);
        put(24, bytes);
        put(88, uint32_t{1});  // session UID
        put(92, uint32_t{64});
        put(96, uint32_t{512});
        put(100, uint32_t{1}); // in use
        put(128, uint32_t{48000});
        put(132, uint32_t{256});

        // Memory mappings are fixed while the guest is paused. If the second
        // write fails, restore the first before publishing any session state.
        if (memory.write(next.workspace, initialized) != cpu::CopyResult::ok)
            throw std::runtime_error("ngs2_workspace_unwritable");
        constexpr auto handle = std::bit_cast<std::array<uint8_t, 8>>(system_handle);
        if (memory.write(output, handle) != cpu::CopyResult::ok) {
            if (memory.write(next.workspace, original) != cpu::CopyResult::ok)
                throw std::runtime_error("ngs2_rollback_failed");
            throw std::runtime_error("ngs2_output_unwritable");
        }
        system_ = next;
        return 0;
    }

private:
    std::optional<System> system_;

    static bool overlap(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size) {
        return a <= b ? b - a < a_size : a - b < b_size;
    }
};
}
