#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <optional>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto video_out_open_nid = "Up36PTk687E";

inline bool video_out_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceVideoOut.prx", video_out_open_nid);
}

// This offline profile owns a single virtual output. The handle is a
// one-based index in this session, never a native display or window.
class VideoOut {
public:
    template<class A> void checkpoint(A& ar) { ar(primary); }

    struct Port {
        uint32_t user, bus, index;
    };

    uint32_t open(uint64_t user, uint64_t bus, uint64_t index, uint64_t param,
                  cpu::GuestMemory* memory = nullptr) {
        if (user != 255 || bus || index || (param && (!memory || !valid_settings(*memory, param))))
            throw std::runtime_error("unsupported_video_out_configuration");
        if (primary) throw std::runtime_error("video_out_already_open");
        primary = Port{255, 0, 0};
        return primary_handle;
    }

    const Port* lookup(uint32_t handle) const {
        return handle == primary_handle && primary ? &*primary : nullptr;
    }

private:
    // AnyPS5 7251c7a8 libSceVideoOut/src/Output.cpp, validateOpenParam.
    // The virtual port has no host service thread. Only read the optional
    // affinity mask when the guest requests it, even at a page boundary.
    static bool valid_settings(cpu::GuestMemory& memory, uint64_t address) {
        static_assert(std::endian::native == std::endian::little);
        std::array<uint8_t, 16> header{};
        if (address > UINT64_MAX - 15 || memory.read(address, header) != cpu::CopyResult::ok)
            return false;
        const auto [size, set_priority, priority, set_affinity] =
            std::bit_cast<std::array<uint32_t, 4>>(header);
        if (size != 16 || set_priority > 1 || set_affinity > 1) return false;
        if (set_priority && (priority < 256 || priority > 767)) return false;
        if (!set_affinity) return true;
        std::array<uint8_t, 8> bytes{};
        if (address > UINT64_MAX - 23 || memory.read(address + header.size(), bytes) != cpu::CopyResult::ok)
            return false;
        const auto mask = std::bit_cast<uint64_t>(bytes);
        return mask && !(mask & ~uint64_t{0x1fff});
    }

    static constexpr uint32_t primary_handle = 1;
    std::optional<Port> primary;
};
}
