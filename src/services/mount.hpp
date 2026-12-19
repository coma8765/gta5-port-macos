#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// Typed names and NIDs verified against boykopovar/AnyPS5 at
// 18251e626141b2f8d3b6e8459270738d8a61b1d1 under core/libs/,
// prx/libSceSaveData.native/include/Api.hpp:26,32 and nid/src/NidCompute.cpp.
inline constexpr auto save_mount_nid = "ZP4e7rlzOUk";
inline constexpr auto save_unmount_nid = "uW4vfTwMQVo";

inline bool save_mount_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSaveData.native.prx", save_mount_nid);
}

inline bool save_unmount_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSaveData.native.prx", save_unmount_nid);
}

// One transient directory per session. No path aliases or host storage.
// Reference layouts in SceTypes.hpp:1662,1681-1688,1697,1712-1722.
// Status codes in prx/libSceSaveData.native/SaveData.hpp:10-29.
struct SaveMount {
    static constexpr uint32_t not_found = 0x809f0008;
    static constexpr uint32_t not_mounted = 0x809f0004;

    static constexpr uint32_t busy = 0x809f0003;

private:
    using Directory = std::array<uint8_t, 32>;
    Directory mounted{};
    Directory saved{};
    struct MountResult {
        char point[16] = "/savedata0";
        uint64_t required_blocks{};
        uint32_t unused{}, status{1};
        uint8_t reserved[28]{};
        uint32_t pad{};
    };
    static_assert(sizeof(MountResult) == 64 && offsetof(MountResult, status) == 28);

    static Directory request(cpu::GuestMemory& memory, uint64_t input, uint64_t output,
                             bool initialized, uint32_t mode, bool may_publish = false) {
        if (!initialized) throw std::runtime_error("save_data_not_initialized");
        if (!output) throw std::runtime_error("invalid_save_mount_result");
        std::array<uint8_t, 80> bytes{};
        if (!input || memory.read(input, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("save_mount_unreadable");
        static_assert(std::endian::native == std::endian::little);
        const auto fields = std::bit_cast<std::array<uint64_t, 10>>(bytes);
        // User 1, 48 requested blocks, resource -1.
        const auto name = fields[1];
        if (!name || fields != std::array<uint64_t, 10>{1, name, 48, 0, mode, UINT32_MAX, 0, 0, 0, 0})
            throw std::runtime_error("unsupported_save_mount");
        Directory directory{};
        if (memory.read(name, directory) != cpu::CopyResult::ok)
            throw std::runtime_error("save_name_unreadable");
        const std::string_view text(reinterpret_cast<const char*>(directory.data()), directory.size());
        const auto end = text.find('\0');
        const auto entry = text.substr(0, end);
        if (end == text.npos || entry.empty() || entry == "." || entry == ".." ||
            entry.find_first_of("/\\:") != text.npos)
            throw std::runtime_error("unsupported_save_name");
        if (mode == 32 || may_publish) {
            auto overlaps = [&](uint64_t start, size_t length) {
                return start <= output ? output - start < length : start - output < sizeof(MountResult);
            };
            if (overlaps(input, bytes.size()) || overlaps(name, directory.size()))
                throw std::runtime_error("invalid_save_mount_result");
        }
        std::fill(directory.begin() + end, directory.end(), 0);
        return directory;
    }

    uint32_t publish(cpu::GuestMemory& memory, uint64_t output, const Directory& directory, uint32_t status) {
        MountResult result;
        result.status = status;
        if (memory.write(output, std::bit_cast<std::array<uint8_t, 64>>(result)) != cpu::CopyResult::ok)
            throw std::runtime_error("save_mount_result_unwritable");
        mounted = saved = directory;
        return 0;
    }

public:
    // The initial read-only sceSaveDataMount3 probe precedes any CREATE2.
    // Export.cpp:1702-1737 leaves the result untouched on NOT_FOUND.
    static uint32_t mount(cpu::GuestMemory& memory, uint64_t input, uint64_t output, bool initialized) {
        request(memory, input, output, initialized, 1);
        return not_found;
    }

    bool active() const { return mounted.front() != 0; }

    // Export.cpp:1702-1737,1783-1802. Publish the new slot only after
    // the complete result reaches checked guest memory.
    uint32_t create(cpu::GuestMemory& memory, uint64_t input, uint64_t output, bool initialized) {
        const auto directory = request(memory, input, output, initialized, 32);
        if (active()) {
            if (directory == mounted) return busy;
            throw std::runtime_error("unsupported_save_slot");
        }
        return publish(memory, output, directory, 1);
    }

    // Resume the checked read-only or CREATE2 caller using this session's
    // mount record. Existing directories survive unmount within the session.
    uint32_t continue_mount(cpu::GuestMemory& memory, uint64_t input, uint64_t output,
                            bool initialized, uint32_t mode) {
        if (mode != 1 && mode != 32) throw std::runtime_error("unsupported_save_mount");
        const auto directory = request(memory, input, output, initialized, mode, saved.front() != 0);
        if (active() && directory == mounted) return busy;
        if (saved.front() && directory != saved) throw std::runtime_error("unsupported_save_slot");
        if (mode == 1 && !saved.front()) return not_found;
        return publish(memory, output, directory, saved.front() ? 0 : 1);
    }

    // sceSaveDataUmount2(uint32_t, const SaveDataMountPoint*).
    // Export.cpp:622-630,2279-2295,2335-2348. Even a zero-filled mount
    // point is a terminated string with no matching slot.
    uint32_t unmount(cpu::GuestMemory& memory, uint64_t mode, uint64_t point, bool initialized) {
        if (!initialized) throw std::runtime_error("save_data_not_initialized");
        if (mode) throw std::runtime_error("unsupported_save_unmount");
        std::array<uint8_t, 16> bytes{};
        if (!point || memory.read(point, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("save_point_unreadable");
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        const auto end = text.find('\0');
        if (end == text.npos) throw std::runtime_error("unsupported_save_point");
        if (!active() || text.substr(0, end) != MountResult{}.point) return not_mounted;
        mounted = {};
        return 0;
    }
};
}
