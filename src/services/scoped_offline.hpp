#pragma once
#include "services/extra_save.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceShare and libSceSaveData. AnyPS5 7251c7a8
// libSceSysmodule/ModuleTable.hpp and libSceShare/Export.cpp.
inline constexpr uint16_t share_module_id = 0x10f;
inline constexpr std::array<std::string_view, 4> scoped_share_nids{
    "nBDD66kiFW8", "0IL1keINExQ", "5wjxESwX68I", "YBiIdcDPrxs"
};
inline constexpr std::array<std::string_view, 3> scoped_save_nids{
    "TywrFKCoLGY", "gjRZNnw0JPE", "yKDy8S5yLA0"
};

class ScopedOffline {
    friend struct Batch6;
    uint32_t loads{};
public:
    ExtraSave extra_save;
    template<class A> void checkpoint(A& ar) { ar(loads); extra_save.checkpoint(ar); }

    bool share_loaded() const { return loads != 0; }
    uint32_t unload_share() {
        if (!loads) return 0x805a1001u;
        --loads;
        return 0;
    }
    uint32_t load_share() {
        if (loads == UINT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }
    uint32_t share(std::string_view nid) const {
        if (!loads) throw std::runtime_error("share_not_loaded");
        for (auto id : scoped_share_nids)
            if (nid == id) return 0; // No capture device, sharing or host UI.
        throw std::runtime_error("unsupported_share_call");
    }
    // libSceSaveData.native/Export.cpp. Empty session with no mounts,
    // event handlers, pending publication or persistent save storage.
    // AnyPS5 7251c7a8 mount3 (Export.cpp:1702) checks a non-null result
    // but leaves it untouched for an absent directory. Unlike mount2 it
    // does not gate opens on initialization, user identity or block count.
    uint32_t mount(cpu::GuestMemory& memory, const cpu::Registers& r) const {
        constexpr uint32_t parameter = 0x809f0000, not_found = 0x809f0008;
        std::array<uint8_t, 80> request{};
        std::array<uint8_t, 32> name{};
        auto read = [&](uint64_t at, auto& bytes) {
            return at && at <= UINT64_MAX - (bytes.size() - 1) &&
                   memory.read(at, bytes) == cpu::CopyResult::ok;
        };
        if (!r.rsi || !read(r.rdi, request)) return parameter;
        uint64_t directory{};
        uint32_t mode{};
        std::memcpy(&directory, request.data() + 8, sizeof(directory));
        std::memcpy(&mode, request.data() + 32, sizeof(mode));
        if (!read(directory, name) || !std::memchr(name.data(), 0, name.size())) return parameter;
        const std::string_view path(reinterpret_cast<const char*>(name.data()));
        if (path.empty() || path == "." || path == ".." ||
            path.find_first_of("/\\:") != std::string_view::npos) return parameter;
        if (mode & 0x24) {
            // AnyPS5 mount3, Export.cpp:1743-1752. This offline store
            // has zero writable blocks. Report the entire shortfall and
            // leave the mount point empty, without probing the host disk.
            constexpr uint64_t max_blocks = 16384;
            constexpr uint32_t no_space_fs = 0x809f000a;
            uint64_t blocks{};
            std::memcpy(&blocks, request.data() + 16, sizeof(blocks));
            const auto required = blocks ? std::min(blocks, max_blocks) : max_blocks;
            std::array<uint8_t, 64> result{};
            std::memcpy(result.data() + 16, &required, sizeof(required));
            if (r.rsi > UINT64_MAX - (result.size() - 1) ||
                memory.write(r.rsi, result) != cpu::CopyResult::ok) return parameter;
            return no_space_fs;
        }
        if (!(mode & 3)) throw std::runtime_error("unsupported_save_mount_mode");
        return not_found;
    }

    // AnyPS5 SaveData.hpp:29-31 and Export.cpp:2279,2335. Umount2
    // checks mode and mount point even before initialization. The scoped
    // zero-capacity store cannot have an active mount.
    uint32_t unmount(cpu::GuestMemory& memory, const cpu::Registers& r) const {
        constexpr uint32_t backup = 0x10000, force = 1, invalidate = 2;
        const auto mode = uint32_t(r.rdi);
        if (mode != invalidate && (mode & ~(backup | force)))
            throw std::runtime_error("unsupported_save_unmount");
        std::array<uint8_t, 16> point{};
        if (!r.rsi || r.rsi > UINT64_MAX - (point.size() - 1) ||
            memory.read(r.rsi, point) != cpu::CopyResult::ok ||
            !std::memchr(point.data(), 0, point.size())) return 0x809f0000;
        return 0x809f0004;
    }

    uint32_t save(std::string_view nid) {
        const auto& [init, create, term] = scoped_save_nids;
        if (nid == init) return extra_save.initialize();
        if (nid == term) return extra_save.terminate();
        if (nid == create) return extra_save.create();
        throw std::runtime_error("unsupported_save_call");
    }
};
}
