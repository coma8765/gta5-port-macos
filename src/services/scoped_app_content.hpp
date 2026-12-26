#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libSceAppContent.txt.
inline constexpr std::array<std::string_view, 2> scoped_app_content_nids{
    "R9lA82OraNs", // sceAppContentInitialize
    "buYbeLOGWmA"  // sceAppContentTemporaryDataMount2
};

// AnyPS5 7251c7a8 core/libs/SceTypes.hpp and prx/libSceAppContent/Export.cpp.
// One serialized session, modern SDK (>= 0x01500000). This reserves a guest
// namespace only. No host path, file operations or persistent data exist.
class ScopedAppContent {
    static constexpr uint32_t not_initialized = 0x80d90001u;
    static constexpr uint32_t parameter = 0x80d90002u;
    static constexpr uint32_t busy = 0x80d90003u;
    static constexpr std::string_view temporary = "/temp0";
    // Immutable package metadata is bound to the checkpoint identity.
    std::array<uint32_t, 4> params{};
    uint32_t loads{};
    bool ready{}, active{};

    static bool valid(uint64_t address, size_t size) {
        return address && address <= UINT64_MAX - (size - 1);
    }

    uint32_t initialize(cpu::GuestMemory& memory, uint64_t init, uint64_t boot) {
        if (ready) return busy;
        std::array<uint8_t, 32> input{};
        std::array<uint8_t, 40> output{};
        if (!valid(init, input.size()) || !valid(boot, output.size()) ||
            memory.read(init, input) != cpu::CopyResult::ok ||
            memory.read(boot, output) != cpu::CopyResult::ok) return parameter;
        // Only the boot attr word at +4 may be nonzero on entry.
        std::fill_n(output.begin() + 4, 4, 0);
        const auto nonzero = [](uint8_t byte) { return byte != 0; };
        if (std::ranges::any_of(input, nonzero) || std::ranges::any_of(output, nonzero))
            return parameter;
        if (memory.write(boot, output) != cpu::CopyResult::ok) return parameter;
        ready = true;
        return 0;
    }

    uint32_t mount(cpu::GuestMemory& memory, uint32_t option, uint64_t point) {
        if (!ready) return not_initialized;
        if (!point || option > 1) return parameter;
        if (active) return busy;
        // Options 0 (preserve) and 1 (format) both start with the session's
        // empty namespace. There is no unmount or backing store in this subset.
        std::array<uint8_t, 16> output{};
        std::ranges::copy(temporary, output.begin());
        if (!valid(point, output.size()) || memory.write(point, output) != cpu::CopyResult::ok)
            return parameter;
        active = true;
        return 0;
    }

public:
    ScopedAppContent() = default;
    explicit ScopedAppContent(std::array<uint32_t, 4> values) : params(values) {}
    const auto& user_defined_params() const { return params; }

    template<class A> void checkpoint(A& ar) { ar(loads, ready, active); }

    // libSceSysmodule/{ModuleTable.hpp,Export.cpp}. The caller qualifies the
    // existing public load binding. Reject internal or unrelated module IDs.
    static constexpr uint16_t module_id = 180;
    uint32_t load(uint64_t id) {
        if (id != module_id) throw std::runtime_error("unsupported_sysmodule_id");
        if (loads == INT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }

    uint32_t unload() {
        if (!loads) return 0x805a1001u;
        if (loads == 1 && active) throw std::runtime_error("app_content_mount_active");
        if (!--loads) { ready = false; }
        return 0;
    }
    uint32_t load_count() const { return loads; }
    bool initialized() const { return ready; }
    bool mounted() const { return active; }
    std::string_view path() const { return active ? temporary : std::string_view{}; }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        if (!loads) throw std::runtime_error("app_content_module_not_loaded");
        if (nid == scoped_app_content_nids[0]) return initialize(memory, r.rdi, r.rsi);
        if (nid == scoped_app_content_nids[1]) return mount(memory, uint32_t(r.rdi), r.rsi);
        throw std::runtime_error("unsupported_app_content_call");
    }
};
}
